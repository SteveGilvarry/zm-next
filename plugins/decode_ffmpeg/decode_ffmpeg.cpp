// decode_ffmpeg.cpp - ZM_PLUG_PROCESS plugin for FFmpeg decoding
#include "stream_choice.hpp"
#include <zm_plugin.h>
#include <nlohmann/json.hpp>
#include <array>
#include <cstring>
#include <vector>
#include <string>
#include <memory>
#include <mutex>
#include <thread>
#include <atomic>
#include <sstream>
#include <map>
#include <cstdint>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#include <libavutil/base64.h>
#include <libavutil/time.h>
}

#ifdef ZMP_WITH_CUDA
#include "zm/dl_compat.hpp"
#include <cuda.h>
extern "C" {
#include <libavutil/hwcontext_cuda.h>
}
#endif

// Map a config "hwaccel" string to an FFmpeg hw device type. "none"/"auto"->NONE
// ("auto" is resolved later by probing). Unknown strings -> NONE.
static enum AVHWDeviceType hwaccel_device_type(const std::string& s) {
    if (s == "cuda")          return AV_HWDEVICE_TYPE_CUDA;
    if (s == "videotoolbox")  return AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
    if (s == "vaapi")         return AV_HWDEVICE_TYPE_VAAPI;
    if (s == "qsv")           return AV_HWDEVICE_TYPE_QSV;
    if (s == "d3d11va")       return AV_HWDEVICE_TYPE_D3D11VA;
    if (s == "dxva2")         return AV_HWDEVICE_TYPE_DXVA2;
    return AV_HWDEVICE_TYPE_NONE;
}

// The decoded-surface pixel format produced by each hw device type.
static enum AVPixelFormat hw_device_pix_fmt(enum AVHWDeviceType t) {
    switch (t) {
        case AV_HWDEVICE_TYPE_CUDA:         return AV_PIX_FMT_CUDA;
        case AV_HWDEVICE_TYPE_VIDEOTOOLBOX: return AV_PIX_FMT_VIDEOTOOLBOX;
        case AV_HWDEVICE_TYPE_VAAPI:        return AV_PIX_FMT_VAAPI;
        case AV_HWDEVICE_TYPE_QSV:          return AV_PIX_FMT_QSV;
        case AV_HWDEVICE_TYPE_D3D11VA:      return AV_PIX_FMT_D3D11;
        case AV_HWDEVICE_TYPE_DXVA2:        return AV_PIX_FMT_DXVA2_VLD;
        default:                            return AV_PIX_FMT_NONE;
    }
}

// Resolve the input codec id from a config "codec" string (with common aliases).
static enum AVCodecID decoder_id_from_name(const std::string& s) {
    if (s == "h264" || s == "avc")            return AV_CODEC_ID_H264;
    if (s == "h265" || s == "hevc")           return AV_CODEC_ID_HEVC;
    if (s == "mjpeg")                         return AV_CODEC_ID_MJPEG;
    if (s == "mpeg4")                         return AV_CODEC_ID_MPEG4;
    if (s == "av1")                           return AV_CODEC_ID_AV1;
    if (s == "vp8")                           return AV_CODEC_ID_VP8;
    if (s == "vp9")                           return AV_CODEC_ID_VP9;
    return AV_CODEC_ID_NONE;
}

// Helper function for error strings
static std::string get_av_error_string(int errnum) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(errnum, errbuf, AV_ERROR_MAX_STRING_SIZE);
    return std::string(errbuf);
}

// The decoder for the one stream this node decodes. A capture can emit several
// streams (a camera's main and sub stream). Each node decodes one of them, so its
// children (motion, detect) only ever see one picture size from one camera. To
// analyse two streams, add a decode node per stream.
struct StreamDecoder {
    AVCodecContext* codec_ctx = nullptr;
    SwsContext* sws_ctx = nullptr;
    int sws_src_w = 0, sws_src_h = 0;    // what sws_ctx was built for
    AVPixelFormat sws_src_fmt = AV_PIX_FMT_NONE;
    int sws_dst_w = 0, sws_dst_h = 0;
    std::array<int, 5> announced{};       // last DecodedFormat published
    AVFrame* sw_frame = nullptr;         // for downloading or converting a frame
    int decode_errors = 0;
    int frames_decoded = 0;
    ~StreamDecoder() {
        if (codec_ctx) avcodec_free_context(&codec_ctx);
        if (sws_ctx) sws_freeContext(sws_ctx);
        if (sw_frame) av_frame_free(&sw_frame);
    }
};

struct DecoderCtx {
    int threads = 0;
    // The stream this node decodes, -1 until DecodeMeta::choice has settled.
    int64_t stream = -1;
    bool other_warned = false;           // logged once that other streams are skipped
    std::string scale = "orig";
    std::string output_format = "yuv420p";
    std::string codec_name = "h264";     // input codec fallback (h264/hevc/...)
    bool auto_codec = true;              // auto-detect input codec from StreamMetadata
    std::unique_ptr<StreamDecoder> dec;  // made on the stream's first frame
    bool hw_tried = false;               // hw device creation attempted
    struct DecodeMeta* meta = nullptr;   // leaked auto-detect state (callback-shared)
    void* meta_sub = nullptr;            // host event subscription handle
    bool hw_decode = false;
    std::string hwaccel = "none";        // none|auto|cuda|videotoolbox|vaapi|qsv|...
    enum AVHWDeviceType hw_type = AV_HWDEVICE_TYPE_NONE;
    enum AVPixelFormat hw_pix_fmt = AV_PIX_FMT_NONE;  // surface fmt for hw_type
    bool use_cuda = false;               // CUDA zero-copy surface path active
    // Emit CUDA / VideoToolbox frames, and software ones with hwaccel "none", as
    // zm_gpu_frame_t descriptors instead of downloading or copying them. The descriptor holds a raw AVFrame* that is unref'd as
    // soon as on_frame returns, so this is only safe when the consumer uses the
    // frame inside that call (decode_detect's internal decoder). In a normal
    // pipeline the host copies the descriptor into a child's queue and the child
    // reads it after the frame is gone, so it stays off by default.
    bool gpu_output = false;
    // Pass on the pictures the decoder still holds as the node stops. For a
    // recording, whose last pictures would otherwise be lost.
    bool flush_on_stop = false;
    AVBufferRef* hw_device_ctx = nullptr;
    AVPixelFormat out_pix_fmt = AV_PIX_FMT_YUV420P;
    std::vector<uint8_t> frame_buf;
    zm_host_api_t* host = nullptr;
    void* host_ctx = nullptr;
    std::mutex mtx;
    std::atomic<bool> running{true};
    ~DecoderCtx() {
        dec.reset();  // the codec context drops its device ref first
        if (hw_device_ctx) av_buffer_unref(&hw_device_ctx);
    }
};

// get_format callback: pick the hw surface format for the configured device.
// Reads the desired format from AVCodecContext::opaque (the DecoderCtx).
static enum AVPixelFormat decode_get_hw_format(AVCodecContext* c,
                                               const enum AVPixelFormat* fmts) {
    auto* ctx = static_cast<DecoderCtx*>(c->opaque);
    const enum AVPixelFormat want = ctx ? ctx->hw_pix_fmt : AV_PIX_FMT_NONE;
    for (const enum AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p)
        if (*p == want) return *p;
    return AV_PIX_FMT_NONE;
}

static void log(zm_host_api_t* host, void* ctx, int lvl, const std::string& msg) {
    if (host && host->log) host->log(ctx, (zm_log_level_t)lvl, msg.c_str());
}

// Auto-detect state shared with the host event callback. Leaked on stop so an
// in-flight callback is always safe.
struct StreamCodecInfo {
    int codec_id = (int)AV_CODEC_ID_NONE;
    std::vector<uint8_t> extradata;   // codec extradata (AVCC/HVCC SPS/PPS)
};
struct DecodeMeta {
    std::atomic<bool> running{true};
    std::mutex mtx;
    std::map<uint32_t, StreamCodecInfo> by_stream;  // StreamMetadata with a stream_id; guarded by mtx
    StreamCodecInfo latest;                         // most recent, for metadata without one; guarded by mtx
    bool have_latest = false;
    zm::StreamChoice choice{zm::StreamChoice::Prefer::Smallest};   // guarded by mtx

    // The codec info for `stream_id`: its own StreamMetadata. A capture whose
    // metadata carries no stream_id gets the latest seen. One that does never
    // borrows another stream's codec (main HEVC, sub H.264 is common).
    bool lookup(uint32_t stream_id, StreamCodecInfo& out) {
        std::lock_guard<std::mutex> lk(mtx);
        auto it = by_stream.find(stream_id);
        if (it != by_stream.end()) { out = it->second; return true; }
        if (by_stream.empty() && have_latest) { out = latest; return true; }
        return false;
    }
    bool tags_streams() {
        std::lock_guard<std::mutex> lk(mtx);
        return !by_stream.empty();
    }
};

// Host event callback: learn the input codec id (and extradata) from the capture
// plugin's video StreamMetadata event, so decode auto-detects H264/HEVC/etc. The
// extradata matters for AVCC/HVCC sources (e.g. MP4 files) where SPS/PPS live out
// of band and the raw packets are length-prefixed, not Annex-B; without it the
// decoder can't parse the bitstream ("no start code found").
static void decode_meta_cb(void* user, const char* json_event) {
    auto* meta = static_cast<DecodeMeta*>(user);
    if (!meta || !meta->running.load() || !json_event) return;
    try {
        auto j = nlohmann::json::parse(json_event);
        if (j.value("event", std::string()) != "StreamMetadata") return;
        if (j.value("media", std::string("video")) != "video") return;
        StreamCodecInfo info;
        info.codec_id = j.value("codec_id", (int)AV_CODEC_ID_NONE);
        std::string ed_b64 = j.value("extradata", std::string());
        if (!ed_b64.empty()) {
            size_t max_out = (ed_b64.size() * 3) / 4 + 1;
            info.extradata.resize(max_out);
            int n = av_base64_decode(info.extradata.data(), ed_b64.c_str(), (int)max_out);
            info.extradata.resize(n > 0 ? n : 0);
        }
        std::lock_guard<std::mutex> lk(meta->mtx);
        if (j.contains("stream_id") && j["stream_id"].is_number_unsigned()) {
            const auto id = j["stream_id"].get<uint32_t>();
            meta->by_stream[id] = info;
            meta->choice.announced(id, j.value("width", 0), j.value("height", 0), j.value("streams", 0),
                                   av_gettime_relative());
        }
        meta->latest = std::move(info);
        meta->have_latest = true;
    } catch (...) {
        // ignore malformed events
    }
}

// Create the hw device once, when the decoder is first made. Frames
// are downloaded to CPU unless gpu_output is set (CUDA / VideoToolbox
// descriptors for a synchronous consumer).
static void ensure_hw_device(DecoderCtx* ctx) {
    if (ctx->hw_tried) return;
    ctx->hw_tried = true;
    enum AVHWDeviceType want = (ctx->hwaccel == "auto")
                                   ? (
#ifdef __APPLE__
                                      AV_HWDEVICE_TYPE_VIDEOTOOLBOX
#else
                                      AV_HWDEVICE_TYPE_CUDA
#endif
                                     )
                                   : hwaccel_device_type(ctx->hwaccel);
    if (want == AV_HWDEVICE_TYPE_NONE) return;
    int herr = av_hwdevice_ctx_create(&ctx->hw_device_ctx, want, nullptr, nullptr, 0);
    if (herr < 0 || !ctx->hw_device_ctx) {
        log(ctx->host, ctx->host_ctx, 2, "decode_ffmpeg: hwaccel '" + ctx->hwaccel +
            "' unavailable (" + get_av_error_string(herr) + "); using software decode");
        if (ctx->hw_device_ctx) av_buffer_unref(&ctx->hw_device_ctx);
        return;
    }
    ctx->hw_type = want;
    ctx->hw_pix_fmt = hw_device_pix_fmt(want);
    ctx->use_cuda = (want == AV_HWDEVICE_TYPE_CUDA);
    log(ctx->host, ctx->host_ctx, 4, "decode_ffmpeg: hardware decode (" + ctx->hwaccel + ")");
}

// The decoder for `stream_id` (the node's stream), created on its first frame
// with the codec from that stream's StreamMetadata when available, else the
// configured fallback. Null while no decoder can be made yet.
static StreamDecoder* ensure_decoder(DecoderCtx* ctx, uint32_t stream_id) {
    if (ctx->dec) return ctx->dec.get();

    StreamCodecInfo info;
    const bool have_meta = ctx->meta && ctx->meta->lookup(stream_id, info);
    // The capture tags metadata by stream but this one's hasn't come yet: wait
    // for it rather than lock in the fallback codec.
    if (ctx->auto_codec && !have_meta && ctx->meta && ctx->meta->tags_streams()) return nullptr;
    const AVCodec* codec = nullptr;
    if (ctx->auto_codec && have_meta && info.codec_id != (int)AV_CODEC_ID_NONE)
        codec = avcodec_find_decoder((enum AVCodecID)info.codec_id);
    if (!codec) {  // fallback to the configured codec name (default "h264")
        enum AVCodecID ncid = decoder_id_from_name(ctx->codec_name);
        codec = (ncid != AV_CODEC_ID_NONE) ? avcodec_find_decoder(ncid)
                                           : avcodec_find_decoder_by_name(ctx->codec_name.c_str());
    }
    if (!codec) return nullptr;  // no metadata yet and no usable fallback; wait

    auto dec = std::make_unique<StreamDecoder>();
    dec->codec_ctx = avcodec_alloc_context3(codec);
    if (!dec->codec_ctx) { log(ctx->host, ctx->host_ctx, 3, "decode_ffmpeg: alloc ctx failed"); return nullptr; }
    dec->codec_ctx->thread_count = ctx->threads;
    dec->codec_ctx->thread_type = ctx->threads > 0 ? FF_THREAD_FRAME : 0;
    dec->codec_ctx->opaque = ctx;  // for the get_format callback

    // Apply extradata (SPS/PPS) from StreamMetadata. Required for AVCC/HVCC
    // sources (length-prefixed NALs, out-of-band parameter sets); harmless for
    // Annex-B sources (RTSP) which simply carry no extradata and parse in-band.
    if (have_meta && !info.extradata.empty()) {
        dec->codec_ctx->extradata =
            (uint8_t*)av_mallocz(info.extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE);
        if (dec->codec_ctx->extradata) {
            std::memcpy(dec->codec_ctx->extradata, info.extradata.data(), info.extradata.size());
            dec->codec_ctx->extradata_size = (int)info.extradata.size();
        }
    }

    ensure_hw_device(ctx);
    if (ctx->hw_device_ctx) {
        dec->codec_ctx->hw_device_ctx = av_buffer_ref(ctx->hw_device_ctx);
        dec->codec_ctx->get_format = decode_get_hw_format;
    }

    if (avcodec_open2(dec->codec_ctx, codec, nullptr) < 0) {
        log(ctx->host, ctx->host_ctx, 3, "decode_ffmpeg: failed to open codec for stream " +
            std::to_string(stream_id));
        return nullptr;
    }
    // integration_smoke.sh greps "decoder ready codec=<name>": keep that prefix.
    log(ctx->host, ctx->host_ctx, 4, std::string("decode_ffmpeg: decoder ready codec=") +
        (codec->name ? codec->name : "?") + " (" + (ctx->auto_codec ? "auto" : "configured") +
        "), output_format=" + ctx->output_format + ", hwaccel=" + ctx->hwaccel +
        ", stream=" + std::to_string(stream_id));
    ctx->dec = std::move(dec);
    return ctx->dec.get();
}
static int process_start(zm_plugin_t* plugin, zm_host_api_t* host, void* host_ctx, const char* json_cfg) {
    using json = nlohmann::json;
    auto ctx = new DecoderCtx();
    ctx->host = host;
    ctx->host_ctx = host_ctx;
    // Parse config
    try {
        auto cfg = json::parse(json_cfg ? json_cfg : "{}");
        ctx->threads = cfg.value("threads", 0);
        // One stream per node. The schema caps stream_filter at one entry; a
        // pipeline file that skips configure validation gets its first entry.
        if (cfg.contains("stream_filter") && cfg["stream_filter"].is_array() &&
            !cfg["stream_filter"].empty()) {
            ctx->stream = cfg["stream_filter"][0].get<int64_t>();
            if (cfg["stream_filter"].size() > 1)
                log(host, host_ctx, 2, "decode_ffmpeg: stream_filter lists " +
                    std::to_string(cfg["stream_filter"].size()) + " streams; decoding only stream " +
                    std::to_string(ctx->stream) + ". Add a decode node per stream.");
        }
        ctx->scale = cfg.value("scale", "orig");
        ctx->output_format = cfg.value("output_format", "yuv420p");
        // "codec" is an OPTIONAL override; without it the input codec is
        // auto-detected from the capture plugin's StreamMetadata.
        if (cfg.contains("codec")) {
            ctx->codec_name = cfg["codec"].get<std::string>();
            ctx->auto_codec = false;
        }
        ctx->hw_decode = cfg.value("hw_decode", false);
        ctx->hwaccel = cfg.value("hwaccel", std::string("none"));
        ctx->gpu_output = cfg.value("gpu_output", false);
        ctx->flush_on_stop = cfg.value("flush_on_stop", false);

        if (ctx->output_format == "rgb24") {
            ctx->out_pix_fmt = AV_PIX_FMT_RGB24;
        } else if (ctx->output_format == "gray" || ctx->output_format == "gray8") {
            ctx->out_pix_fmt = AV_PIX_FMT_GRAY8;
        } else {
            ctx->out_pix_fmt = AV_PIX_FMT_YUV420P;
        }
    } catch (...) {
        log(host, host_ctx, 3, "decode_ffmpeg: failed to parse config");
        delete ctx;
        return -1;
    }

    // Subscribe (via the host) to learn the input codec from StreamMetadata. The
    // decoder is created lazily on the first frame (by then metadata has arrived).
    ctx->meta = new DecodeMeta();
    if (ctx->stream >= 0) ctx->meta->choice.set(static_cast<uint32_t>(ctx->stream));
    if (host && host->subscribe_evt)
        ctx->meta_sub = host->subscribe_evt(host_ctx, &decode_meta_cb, ctx->meta);

    log(host, host_ctx, 4, std::string("decode_ffmpeg: started (codec=") +
        (ctx->auto_codec ? "auto" : ctx->codec_name) + ")");
    plugin->instance = ctx;
    return 0;
}

static void send_decoded(DecoderCtx* ctx, StreamDecoder* dec, const zm_frame_hdr_t* hdr);

static void process_stop(zm_plugin_t* plugin) {
    if (!plugin || !plugin->instance) return;
    auto ctx = static_cast<DecoderCtx*>(plugin->instance);
    ctx->running = false;
    if (ctx->flush_on_stop && ctx->dec && avcodec_send_packet(ctx->dec->codec_ctx, nullptr) == 0) {
        zm_frame_hdr_t hdr{};
        hdr.stream_id = static_cast<uint32_t>(ctx->stream);
        send_decoded(ctx, ctx->dec.get(), &hdr);
    }
    // Stop metadata deliveries; the DecodeMeta is intentionally leaked so an
    // in-flight callback can't dereference freed memory.
    if (ctx->host && ctx->host->unsubscribe_evt && ctx->meta_sub)
        ctx->host->unsubscribe_evt(ctx->host_ctx, ctx->meta_sub);
    if (ctx->meta) ctx->meta->running.store(false);
    delete ctx;
    plugin->instance = nullptr;
}


#ifdef ZMP_WITH_CUDA
// Wait until NVDEC has finished writing the surface FFmpeg just returned. FFmpeg
// queues that write on its own stream, in its own CUDA context, so a consumer can
// neither see it nor wait for it, and reading early yields the previous picture
// held by the same pooled memory. libcuda is loaded at run time, as FFmpeg does,
// so a CUDA build still loads on a machine without an NVIDIA driver.
static bool wait_for_cuda_surface(AVBufferRef* device_ref) {
    struct Cuda {
        decltype(&cuCtxPushCurrent) push = nullptr;
        decltype(&cuCtxPopCurrent) pop = nullptr;
        decltype(&cuStreamSynchronize) sync = nullptr;
        Cuda() {
            void* lib = zm_dlopen("libcuda.so.1");
            if (!lib) return;
            push = reinterpret_cast<decltype(push)>(zm_dlsym(lib, "cuCtxPushCurrent_v2"));
            pop = reinterpret_cast<decltype(pop)>(zm_dlsym(lib, "cuCtxPopCurrent_v2"));
            sync = reinterpret_cast<decltype(sync)>(zm_dlsym(lib, "cuStreamSynchronize"));
        }
    };
    static const Cuda cuda;
    if (!device_ref || !cuda.push || !cuda.pop || !cuda.sync) return false;
    const auto* dev = reinterpret_cast<const AVHWDeviceContext*>(device_ref->data);
    const auto* cu = static_cast<const AVCUDADeviceContext*>(dev->hwctx);
    if (cuda.push(cu->cuda_ctx) != CUDA_SUCCESS) return false;
    const bool ok = cuda.sync(cu->stream) == CUDA_SUCCESS;
    CUcontext popped;
    cuda.pop(&popped);
    return ok;
}
#endif

// The picture as 8-bit 4:2:0: itself when it is, else converted into dec->sw_frame
// (a new buffer each time, as the consumer may keep a reference). Null on failure.
static const AVFrame* as_yuv420(StreamDecoder* dec, const AVFrame* f) {
    if (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P) return f;
    const auto fmt = static_cast<AVPixelFormat>(f->format);
    dec->sws_ctx = sws_getCachedContext(dec->sws_ctx, f->width, f->height, fmt, f->width, f->height,
                                        AV_PIX_FMT_YUV420P, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!dec->sw_frame) dec->sw_frame = av_frame_alloc();
    if (!dec->sws_ctx || !dec->sw_frame) return nullptr;
    av_frame_unref(dec->sw_frame);
    dec->sw_frame->format = AV_PIX_FMT_YUV420P;
    dec->sw_frame->width = f->width;
    dec->sw_frame->height = f->height;
    if (av_frame_get_buffer(dec->sw_frame, 0) < 0) return nullptr;
    if (sws_scale(dec->sws_ctx, f->data, f->linesize, 0, f->height, dec->sw_frame->data, dec->sw_frame->linesize) < 0)
        return nullptr;
    return dec->sw_frame;
}

// Standardized single-buffer on_frame: buf = [zm_frame_hdr_t][payload]
static void process_on_frame(zm_plugin_t* plugin, const void* buf, size_t size) {
    if (!plugin || !plugin->instance || !buf || size < sizeof(zm_frame_hdr_t)) return;
    auto ctx = static_cast<DecoderCtx*>(plugin->instance);
    std::lock_guard<std::mutex> lock(ctx->mtx);
    const zm_frame_hdr_t* hdr = (const zm_frame_hdr_t*)buf;
    // Only decode compressed video. Anything else (compressed audio, already-
    // decoded frames, GPU surfaces) is forwarded downstream untouched so audio
    // and other consumers still receive it.
    if (hdr->hw_type != ZM_FRAME_COMPRESSED) {
        if (ctx->host && ctx->host->on_frame) ctx->host->on_frame(ctx->host_ctx, buf, size);
        return;
    }
    // Decode one stream. A capture may fan out several (e.g. a 4K record-only
    // stream + a 720p detect stream); drop the rest here so we never decode the
    // expensive one. Recording reads compressed frames directly. Without
    // stream_filter the smallest is the one.
    int64_t want;
    {
        std::lock_guard<std::mutex> lk(ctx->meta->mtx);
        want = ctx->meta->choice.for_frame(hdr->stream_id, av_gettime_relative());
    }
    if (want < 0) return;   // another stream may be smaller; it is still connecting
    if (want != ctx->stream) {
        ctx->stream = want;
        ctx->dec.reset();
        ctx->other_warned = false;
        log(ctx->host, ctx->host_ctx, 4, "decode_ffmpeg: decoding stream " + std::to_string(want));
    }
    if (static_cast<int64_t>(hdr->stream_id) != ctx->stream) {
        if (!ctx->other_warned) {
            ctx->other_warned = true;
            log(ctx->host, ctx->host_ctx, 4, "decode_ffmpeg: skipping stream " +
                std::to_string(hdr->stream_id) + "; this node decodes stream " +
                std::to_string(ctx->stream) + ". Set stream_filter to choose, and add a decode node per stream.");
        }
        return;
    }
    // Create the decoder on first use (codec auto-detected from StreamMetadata,
    // else the configured fallback). Skip the frame until a decoder can be made.
    StreamDecoder* dec = ensure_decoder(ctx, hdr->stream_id);
    if (!dec) return;
    if (hdr->bytes == 0) return; // GPU surface handle not supported
    if (size < sizeof(zm_frame_hdr_t) + hdr->bytes) return;
    
    const uint8_t* payload = (const uint8_t*)buf + sizeof(zm_frame_hdr_t);
    
    AVPacket* pkt = av_packet_alloc();
    if (!pkt) {
        log(ctx->host, ctx->host_ctx, 3, "decode_ffmpeg: failed to allocate packet");
        return;
    }
    
    pkt->data = (uint8_t*)payload;
    pkt->size = hdr->bytes;
    // Carry the source timestamp (microseconds) into the packet so the decoder
    // returns it as best_effort_timestamp on the decoded frame; otherwise every
    // downstream consumer (motion, detect, store) sees AV_NOPTS_VALUE.
    pkt->pts = pkt->dts = static_cast<int64_t>(hdr->pts_usec);
    if (hdr->flags & ZM_FLAG_HIDDEN) pkt->flags |= AV_PKT_FLAG_DISCARD;

    int ret = avcodec_send_packet(dec->codec_ctx, pkt);
    if (ret < 0) {
        dec->decode_errors++;
        if (dec->decode_errors % 10 == 1) { // Log every 10th error
            std::ostringstream oss;
            oss << "decode_ffmpeg: send_packet failed: " << get_av_error_string(ret) 
                << " (error #" << dec->decode_errors << ")";
            log(ctx->host, ctx->host_ctx, 3, oss.str());
        }
        av_packet_free(&pkt);
        return;
    }
    
    av_packet_free(&pkt);
    send_decoded(ctx, dec, hdr);
}

// Whether the video itself carries a mark that tells a player to turn or flip it.
static bool is_turned(const AVFrame* f) {
    const AVFrameSideData* sd = av_frame_get_side_data(f, AV_FRAME_DATA_DISPLAYMATRIX);
    constexpr int32_t kAsStored[9] = {1 << 16, 0, 0, 0, 1 << 16, 0, 0, 0, 1 << 30};
    return sd && (sd->size < sizeof(kAsStored) || std::memcmp(sd->data, kAsStored, sizeof(kAsStored)) != 0);
}

// Pass on every picture the decoder has ready, as `hdr`'s stream.
static void send_decoded(DecoderCtx* ctx, StreamDecoder* dec, const zm_frame_hdr_t* hdr) {
    AVFrame* avf = av_frame_alloc();
    if (!avf) {
        log(ctx->host, ctx->host_ctx, 3, "decode_ffmpeg: failed to allocate frame");
        return;
    }
    
    while (avcodec_receive_frame(dec->codec_ctx, avf) == 0) {
        dec->frames_decoded++;

        // Zero-copy GPU path (gpu_output only): the frame is a CUDA surface. Emit a
        // descriptor referencing the device memory instead of downloading/converting
        // on CPU. The AVFrame is valid only for this synchronous on_frame call.
        if (ctx->gpu_output && avf->format == AV_PIX_FMT_CUDA && avf->hw_frames_ctx) {
#ifdef ZMP_WITH_CUDA
            if (!wait_for_cuda_surface(dec->codec_ctx->hw_device_ctx)) {
                // Not safe to read: drop it rather than pass on an old picture.
                if (dec->decode_errors++ % 100 == 0)
                    log(ctx->host, ctx->host_ctx, 3,
                        "decode_ffmpeg: waiting for the CUDA surface failed; frame dropped");
                av_frame_unref(avf);
                continue;
            }
#endif
            zm_gpu_frame_t g{};
            g.hw_type = ZM_HW_CUDA;
            g.width = avf->width;
            g.height = avf->height;
            auto* fctx = reinterpret_cast<AVHWFramesContext*>(avf->hw_frames_ctx->data);
            g.pix_fmt = static_cast<uint32_t>(fctx ? fctx->sw_format : AV_PIX_FMT_NV12);
            for (int i = 0; i < 4; ++i) {
                g.plane_ptr[i] = reinterpret_cast<uint64_t>(avf->data[i]);
                g.linesize[i] = static_cast<uint32_t>(avf->linesize[i]);
            }
            g.av_frame = reinterpret_cast<uint64_t>(avf);
            g.device_ctx = reinterpret_cast<uint64_t>(dec->codec_ctx->hw_device_ctx);

            std::vector<uint8_t> out_buf(sizeof(zm_frame_hdr_t) + sizeof(zm_gpu_frame_t));
            zm_frame_hdr_t out_hdr = *hdr;
            out_hdr.hw_type = ZM_HW_CUDA;
            out_hdr.bytes = sizeof(zm_gpu_frame_t);
            out_hdr.pts_usec = avf->best_effort_timestamp;
            memcpy(out_buf.data(), &out_hdr, sizeof(zm_frame_hdr_t));
            memcpy(out_buf.data() + sizeof(zm_frame_hdr_t), &g, sizeof(zm_gpu_frame_t));

            if (ctx->host && ctx->host->on_frame)
                ctx->host->on_frame(ctx->host_ctx, out_buf.data(), out_buf.size());
            av_frame_unref(avf);
            continue;  // next frame; skip the CPU swscale path below
        }

        // Zero-copy VideoToolbox path (Apple, gpu_output only): pass the
        // CVPixelBuffer surface through as a GPU descriptor (the AVFrame holds it in
        // data[3]) instead of downloading to CPU. The Metal HwBackend acquire()s it
        // (av_frame_clone refs the CVPixelBuffer) within this on_frame call — same
        // contract as the CUDA path above.
        if (ctx->gpu_output && avf->format == AV_PIX_FMT_VIDEOTOOLBOX) {
            zm_gpu_frame_t g{};
            g.hw_type = ZM_HW_VTB;
            g.width = avf->width;
            g.height = avf->height;
            g.pix_fmt = static_cast<uint32_t>(AV_PIX_FMT_NV12);  // VTB surface is NV12
            g.av_frame = reinterpret_cast<uint64_t>(avf);

            std::vector<uint8_t> out_buf(sizeof(zm_frame_hdr_t) + sizeof(zm_gpu_frame_t));
            zm_frame_hdr_t out_hdr = *hdr;
            out_hdr.hw_type = ZM_HW_VTB;
            out_hdr.bytes = sizeof(zm_gpu_frame_t);
            out_hdr.pts_usec = avf->best_effort_timestamp;
            memcpy(out_buf.data(), &out_hdr, sizeof(zm_frame_hdr_t));
            memcpy(out_buf.data() + sizeof(zm_frame_hdr_t), &g, sizeof(zm_gpu_frame_t));

            if (ctx->host && ctx->host->on_frame)
                ctx->host->on_frame(ctx->host_ctx, out_buf.data(), out_buf.size());
            av_frame_unref(avf);
            continue;  // skip the CPU download/swscale path below
        }

        // Any other hardware frame (every hw type when gpu_output is off; VAAPI/QSV
        // always): download to CPU and continue through the normal swscale path.
        // Software frames skip this.
        if (avf->hw_frames_ctx && avf->format == ctx->hw_pix_fmt) {
            // One-time confirmation that decode produced a hardware surface (e.g.
            // AV_PIX_FMT_D3D11 for d3d11va on the Intel media engine) before the
            // CPU download. Lets a probe verify the HW-decode path is truly active.
            static bool s_logged_hw_surface = false;
            if (!s_logged_hw_surface) {
                s_logged_hw_surface = true;
                const char* pfn = av_get_pix_fmt_name((AVPixelFormat)avf->format);
                log(ctx->host, ctx->host_ctx, 1,
                    std::string("decode_ffmpeg: HW surface decoded (format=") +
                    (pfn ? pfn : "?") + ", hwaccel=" + ctx->hwaccel + ")");
            }
            if (!dec->sw_frame) dec->sw_frame = av_frame_alloc();
            const int64_t pts = avf->best_effort_timestamp;
            if (av_hwframe_transfer_data(dec->sw_frame, avf, 0) < 0) {
                log(ctx->host, ctx->host_ctx, 3, "decode_ffmpeg: hw frame download failed");
                av_frame_unref(avf);
                continue;
            }
            av_frame_unref(avf);
            av_frame_move_ref(avf, dec->sw_frame);  // avf now holds the CPU frame
            avf->best_effort_timestamp = pts;
        }

        // Software picture, no copy (gpu_output with hwaccel none): a descriptor for
        // the decoder's own frame, valid during this call like the GPU ones. Always
        // 8-bit 4:2:0; a camera's other formats are converted first.
        if (ctx->gpu_output && ctx->hwaccel == "none") {
            const AVFrame* pic = as_yuv420(dec, avf);
            if (pic) {
                std::vector<uint8_t> out_buf(sizeof(zm_frame_hdr_t) + sizeof(zm_gpu_frame_t));
                zm_gpu_frame_t g{};
                g.hw_type = ZM_HW_CPU;
                g.pix_fmt = static_cast<uint32_t>(pic->format);
                g.width = pic->width;
                g.height = pic->height;
                for (int i = 0; i < 3; ++i) {
                    g.plane_ptr[i] = reinterpret_cast<uint64_t>(pic->data[i]);
                    g.linesize[i] = static_cast<uint32_t>(pic->linesize[i]);
                }
                g.av_frame = reinterpret_cast<uint64_t>(pic);
                zm_frame_hdr_t out_hdr = *hdr;
                out_hdr.hw_type = ZM_HW_CPU;
                out_hdr.bytes = sizeof(zm_gpu_frame_t);
                out_hdr.pts_usec = avf->best_effort_timestamp;
                memcpy(out_buf.data(), &out_hdr, sizeof(zm_frame_hdr_t));
                memcpy(out_buf.data() + sizeof(zm_frame_hdr_t), &g, sizeof(zm_gpu_frame_t));
                if (ctx->host && ctx->host->on_frame)
                    ctx->host->on_frame(ctx->host_ctx, out_buf.data(), out_buf.size());
            } else if (dec->decode_errors++ % 100 == 0) {
                log(ctx->host, ctx->host_ctx, 3, "decode_ffmpeg: converting the picture to yuv420p failed; frame dropped");
            }
            av_frame_unref(avf);
            continue;
        }

        int w = avf->width, h = avf->height;
        AVPixelFormat src_pix_fmt = (AVPixelFormat)avf->format;
        
        // Log frame info occasionally
        if (dec->frames_decoded % 100 == 1) {
            std::ostringstream oss;
            oss << "decode_ffmpeg: stream " << hdr->stream_id << " decoded frame #" << dec->frames_decoded 
                << " size=" << w << "x" << h << " fmt=" << av_get_pix_fmt_name(src_pix_fmt);
            log(ctx->host, ctx->host_ctx, 4, oss.str());
        }
        
        // Output dimensions
        int out_w = w, out_h = h;
        if (ctx->scale == "720p") {
            out_w = 1280;
            out_h = 720;
        } else if (ctx->scale != "orig" && ctx->scale.find('x') != std::string::npos) {
            if (sscanf(ctx->scale.c_str(), "%dx%d", &out_w, &out_h) != 2 || out_w <= 0 || out_h <= 0) {
                out_w = w;
                out_h = h;
            }
        }

        // Setup swscale context if needed (format conversion or scaling), rebuilt
        // when this stream's source size/format or the output size changes.
        bool needs_conversion = (src_pix_fmt != ctx->out_pix_fmt) || (out_w != w) || (out_h != h);

        if (needs_conversion &&
            (!dec->sws_ctx || dec->sws_src_w != w || dec->sws_src_h != h || dec->sws_src_fmt != src_pix_fmt ||
             dec->sws_dst_w != out_w || dec->sws_dst_h != out_h)) {
            if (dec->sws_ctx) sws_freeContext(dec->sws_ctx);
            dec->sws_ctx = sws_getContext(w, h, src_pix_fmt, out_w, out_h, ctx->out_pix_fmt,
                                          SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!dec->sws_ctx) {
                log(ctx->host, ctx->host_ctx, 3, "decode_ffmpeg: failed to create swscale context");
                av_frame_free(&avf);
                return;
            }
            dec->sws_src_w = w;
            dec->sws_src_h = h;
            dec->sws_src_fmt = src_pix_fmt;
            dec->sws_dst_w = out_w;
            dec->sws_dst_h = out_h;
            std::ostringstream oss;
            oss << "decode_ffmpeg: stream " << hdr->stream_id << " swscale " << w << "x" << h << " "
                << av_get_pix_fmt_name(src_pix_fmt) << " -> " << out_w << "x" << out_h << " "
                << av_get_pix_fmt_name(ctx->out_pix_fmt);
            log(ctx->host, ctx->host_ctx, 4, oss.str());
        }
        // Calculate output buffer size
        int out_size = av_image_get_buffer_size(ctx->out_pix_fmt, out_w, out_h, 1);
        if (out_size < 0) {
            log(ctx->host, ctx->host_ctx, 3, "decode_ffmpeg: failed to calculate output buffer size");
            av_frame_free(&avf);
            return;
        }
        
        ctx->frame_buf.resize(out_size);
        
        if (needs_conversion && dec->sws_ctx) {
            // Use swscale for format conversion/scaling
            uint8_t* dst_data[4];
            int dst_linesize[4];
            
            int ret = av_image_fill_arrays(dst_data, dst_linesize, ctx->frame_buf.data(), 
                                     ctx->out_pix_fmt, out_w, out_h, 1);
            if (ret < 0) {
                log(ctx->host, ctx->host_ctx, 3, "decode_ffmpeg: failed to setup output arrays");
                av_frame_free(&avf);
                return;
            }
            
            ret = sws_scale(dec->sws_ctx, avf->data, avf->linesize, 0, h, dst_data, dst_linesize);
            if (ret < 0) {
                log(ctx->host, ctx->host_ctx, 3, "decode_ffmpeg: swscale failed");
                av_frame_free(&avf);
                return;
            }
        } else {
            // Direct copy when no conversion needed
            av_image_copy_to_buffer(ctx->frame_buf.data(), out_size, 
                                  (const uint8_t**)avf->data, avf->linesize,
                                  ctx->out_pix_fmt, out_w, out_h, 1);
        }
        
        // Allocate output buffer with header
        std::vector<uint8_t> out_buf(sizeof(zm_frame_hdr_t) + ctx->frame_buf.size());
        zm_frame_hdr_t out_hdr = *hdr;
        
        // Set frame format based on output pixel format
        if (ctx->out_pix_fmt == AV_PIX_FMT_RGB24) {
            out_hdr.hw_type = ZM_FRAME_RGB24;
        } else if (ctx->out_pix_fmt == AV_PIX_FMT_GRAY8) {
            out_hdr.hw_type = ZM_FRAME_GRAYSCALE;
        } else {
            out_hdr.hw_type = ZM_FRAME_YUV420P;
        }
        
        out_hdr.bytes = ctx->frame_buf.size();
        out_hdr.pts_usec = avf->best_effort_timestamp;

        // A frame carries no dimensions, so say what this stream's frames are
        // before the first one goes out, and again if the size changes. The source's
        // size is before scaling, and "turned" says that a player turns or flips it.
        const std::array<int, 5> format{out_w, out_h, w, h, is_turned(avf)};
        if (dec->announced != format && ctx->host && ctx->host->publish_evt) {
            dec->announced = format;
            std::ostringstream ev;
            ev << "{\"event\":\"DecodedFormat\",\"stream_id\":" << hdr->stream_id << ",\"width\":" << out_w
               << ",\"height\":" << out_h << ",\"format\":\"" << av_get_pix_fmt_name(ctx->out_pix_fmt)
               << "\",\"source_width\":" << w << ",\"source_height\":" << h
               << ",\"turned\":" << (format[4] ? "true" : "false") << "}";
            ctx->host->publish_evt(ctx->host_ctx, ev.str().c_str());
        }
        
        memcpy(out_buf.data(), &out_hdr, sizeof(zm_frame_hdr_t));
        memcpy(out_buf.data() + sizeof(zm_frame_hdr_t), ctx->frame_buf.data(), ctx->frame_buf.size());
        
        // Send frame to next plugin
        if (ctx->host && ctx->host->on_frame) {
            ctx->host->on_frame(ctx->host_ctx, out_buf.data(), out_buf.size());
        }
        
        // Log successful frame processing occasionally
        if (dec->frames_decoded % 100 == 0) {
            std::ostringstream oss;
            oss << "decode_ffmpeg: stream " << hdr->stream_id << " processed " << dec->frames_decoded << " frames, " 
                << dec->decode_errors << " errors, output=" << ctx->frame_buf.size() << " bytes";
            log(ctx->host, ctx->host_ctx, 4, oss.str());
        }
    }
    av_frame_free(&avf);
}

extern "C" ZM_PLUGIN_EXPORT void zm_plugin_init(zm_plugin_t* plugin) {
    if (!plugin) return;
    plugin->version = 1;
    plugin->type = ZM_PLUGIN_PROCESS;
    plugin->instance = nullptr;
    plugin->start = process_start;
    plugin->stop = process_stop;
    // Adapter for correct function pointer signature
    plugin->on_frame = process_on_frame;
}
