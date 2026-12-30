#include "recording.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <stdexcept>

namespace zm::redact {
namespace {

void check(int ret, const char* what) {
    if (ret >= 0) return;
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(ret, text, sizeof text);
    throw std::runtime_error(std::string(what) + ": " + text);
}

struct Freer {
    void operator()(AVFormatContext* p) const { avformat_close_input(&p); }
    void operator()(AVCodecContext* p) const { avcodec_free_context(&p); }
    void operator()(AVFrame* p) const { av_frame_free(&p); }
    void operator()(AVPacket* p) const { av_packet_free(&p); }
    void operator()(SwsContext* p) const { sws_freeContext(p); }
};
template <class T> using Owned = std::unique_ptr<T, Freer>;

struct Out {
    AVFormatContext* ctx = nullptr;
    ~Out() {
        if (!ctx) return;
        if (ctx->pb) avio_closep(&ctx->pb);
        avformat_free_context(ctx);
    }
};

Owned<AVFormatContext> open(const std::string& file) {
    // FFmpeg goes by the content: a text file can be a list that names other files.
    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "format_whitelist", "mov,mp4,matroska,webm,mpegts,mpeg,avi,flv,asf,ogg", 0);
    AVFormatContext* raw = nullptr;
    const int opened = avformat_open_input(&raw, file.c_str(), nullptr, &opts);
    av_dict_free(&opts);
    check(opened, "the recording can't be opened");
    Owned<AVFormatContext> in(raw);
    check(avformat_find_stream_info(raw, nullptr), "the recording can't be read");
    return in;
}

// The first of its kind, as capture_file takes it.
int find(const AVFormatContext* in, AVMediaType type) {
    for (unsigned i = 0; i < in->nb_streams; ++i)
        if (in->streams[i]->codecpar->codec_type == type) return static_cast<int>(i);
    return -1;
}

constexpr AVRational kMicro{1, 1000000};

}  // namespace

Recording probe(const std::string& file) {
    const auto in = open(file);
    const int v = find(in.get(), AVMEDIA_TYPE_VIDEO);
    if (v < 0) throw std::runtime_error("the recording has no video");
    const AVStream* s = in->streams[v];
    Recording r;
    r.width = s->codecpar->width;
    r.height = s->codecpar->height;
    r.sound = find(in.get(), AVMEDIA_TYPE_AUDIO) >= 0;
    if (s->avg_frame_rate.num > 0 && s->avg_frame_rate.den > 0) r.fps = av_q2d(s->avg_frame_rate);
    r.frames = s->nb_frames;
    if (r.frames <= 0 && in->duration > 0) r.frames = static_cast<int64_t>(in->duration / 1e6 * (r.fps > 0 ? r.fps : 25));
    const AVPacketSideData* sd = av_packet_side_data_get(s->codecpar->coded_side_data, s->codecpar->nb_coded_side_data,
                                                         AV_PKT_DATA_DISPLAYMATRIX);
    // Not by its angle: that is 0 for a flip from top to bottom.
    constexpr int32_t kAsStored[9] = {1 << 16, 0, 0, 0, 1 << 16, 0, 0, 0, 1 << 30};
    r.turned = sd && (sd->size < sizeof(kAsStored) || std::memcmp(sd->data, kAsStored, sizeof(kAsStored)) != 0);
    if (r.width <= 0 || r.height <= 0) throw std::runtime_error("the size of the recording's picture is unknown");
    return r;
}

void read_pictures(const std::string& file, const std::function<bool(const Picture&)>& each) {
    const auto in = open(file);
    const int v = find(in.get(), AVMEDIA_TYPE_VIDEO);
    if (v < 0) throw std::runtime_error("the recording has no video");
    const AVStream* s = in->streams[v];
    const AVCodec* codec = avcodec_find_decoder(s->codecpar->codec_id);
    if (!codec) throw std::runtime_error("no decoder for the recording's video");
    Owned<AVCodecContext> dec(avcodec_alloc_context3(codec));
    check(avcodec_parameters_to_context(dec.get(), s->codecpar), "the decoder can't be set up");
    dec->thread_count = 4;
    check(avcodec_open2(dec.get(), codec, nullptr), "the decoder can't be opened");

    Owned<AVPacket> pkt(av_packet_alloc());
    Owned<AVFrame> frame(av_frame_alloc());
    Owned<SwsContext> sws;
    bool more = true;
    const auto drain = [&] {
        while (more && avcodec_receive_frame(dec.get(), frame.get()) == 0) {
            Picture p;
            p.pts_usec = av_rescale_q(frame->best_effort_timestamp, s->time_base, kMicro);
            p.width = frame->width;
            p.height = frame->height;
            p.yuv420 = frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUVJ420P;
            for (int c = 0; c < 3; ++c) {
                p.plane[c] = frame->data[c];
                p.stride[c] = frame->linesize[c];
            }
            p.rgb = [&](int max_width, std::vector<uint8_t>& rgb, int& w, int& h) {
                w = std::min(max_width, frame->width);
                h = std::max(1, static_cast<int>(std::lround(static_cast<double>(frame->height) * w / frame->width)));
                sws.reset(sws_getContext(frame->width, frame->height, static_cast<AVPixelFormat>(frame->format), w, h,
                                         AV_PIX_FMT_RGB24, SWS_AREA, nullptr, nullptr, nullptr));
                if (!sws) return false;
                rgb.resize(static_cast<size_t>(w) * h * 3);
                uint8_t* dst[4] = {rgb.data(), nullptr, nullptr, nullptr};
                const int stride[4] = {w * 3, 0, 0, 0};
                return sws_scale(sws.get(), frame->data, frame->linesize, 0, frame->height, dst, stride) > 0;
            };
            more = each(p);
            av_frame_unref(frame.get());
        }
    };
    while (more && av_read_frame(in.get(), pkt.get()) >= 0) {
        if (pkt->stream_index == v && avcodec_send_packet(dec.get(), pkt.get()) == 0) drain();
        av_packet_unref(pkt.get());
    }
    if (more && avcodec_send_packet(dec.get(), nullptr) == 0) drain();
}

std::string write_copy(const std::string& masked, const std::string& original, bool sound, const std::string& file) {
    const auto video = open(masked);
    const int v = find(video.get(), AVMEDIA_TYPE_VIDEO);
    if (v < 0) throw std::runtime_error("the masked video is empty");
    const auto other = open(original);
    const int ov = find(other.get(), AVMEDIA_TYPE_VIDEO);
    if (ov < 0) throw std::runtime_error("the recording has no video");
    const int a = sound ? find(other.get(), AVMEDIA_TYPE_AUDIO) : -1;

    // MP4 plays everywhere. It can't hold every kind of sound a camera sends.
    const AVOutputFormat* mp4 = av_guess_format("mp4", nullptr, nullptr);
    const bool fits = mp4 && (a < 0 || avformat_query_codec(mp4, other->streams[a]->codecpar->codec_id,
                                                            FF_COMPLIANCE_NORMAL) == 1);
    Out out;
    check(avformat_alloc_output_context2(&out.ctx, nullptr, fits ? "mp4" : "matroska", file.c_str()),
          "the copy can't be made");
    out.ctx->flags |= AVFMT_FLAG_BITEXACT;   // no writing application or date
    const auto add = [&](const AVStream* from) {
        AVStream* to = avformat_new_stream(out.ctx, nullptr);
        if (!to) throw std::runtime_error("the copy can't be made");
        check(avcodec_parameters_copy(to->codecpar, from->codecpar), "the copy can't be made");
        to->codecpar->codec_tag = 0;
        to->time_base = from->time_base;
        return to;
    };
    AVStream* to_video = add(video->streams[v]);
    to_video->sample_aspect_ratio = to_video->codecpar->sample_aspect_ratio =
        av_guess_sample_aspect_ratio(other.get(), other->streams[ov], nullptr);
    AVStream* to_sound = a >= 0 ? add(other->streams[a]) : nullptr;
    check(avio_open(&out.ctx->pb, file.c_str(), AVIO_FLAG_WRITE), "the copy can't be written");
    AVDictionary* opts = nullptr;
    if (fits) av_dict_set(&opts, "movflags", "+faststart", 0);
    const int started = avformat_write_header(out.ctx, &opts);
    av_dict_free(&opts);
    check(started, "the copy can't be written");

    // The masked video starts at zero. The sound's zero is the original's first picture.
    int64_t sound_zero = 0;
    if (a >= 0) {
        const int64_t start = other->streams[ov]->start_time;
        if (start != AV_NOPTS_VALUE) sound_zero = av_rescale_q(start, other->streams[ov]->time_base, other->streams[a]->time_base);
    }
    int64_t video_zero = AV_NOPTS_VALUE;
    Owned<AVPacket> vp(av_packet_alloc()), ap(av_packet_alloc());
    const auto next = [](AVFormatContext* in, int stream, AVPacket* p) {
        if (!in) return false;
        while (av_read_frame(in, p) >= 0) {
            if (p->stream_index == stream && p->pts != AV_NOPTS_VALUE) return true;
            av_packet_unref(p);
        }
        return false;
    };
    const auto write = [&](AVPacket* p, const AVStream* from, AVStream* to, int64_t zero) {
        p->pts -= zero;
        p->dts = p->dts == AV_NOPTS_VALUE ? p->pts : p->dts - zero;
        av_packet_rescale_ts(p, from->time_base, to->time_base);
        p->stream_index = to->index;
        p->pos = -1;
        check(av_interleaved_write_frame(out.ctx, p), "the copy can't be written");
    };
    bool have_v = next(video.get(), v, vp.get()), have_a = next(a >= 0 ? other.get() : nullptr, a, ap.get());
    if (have_v) video_zero = vp->pts;
    while (have_v || have_a) {
        const bool take_video = have_v && (!have_a || av_compare_ts(vp->pts - video_zero, video->streams[v]->time_base,
                                                                    ap->pts - sound_zero, other->streams[a]->time_base) <= 0);
        if (take_video) {
            write(vp.get(), video->streams[v], to_video, video_zero);
            have_v = next(video.get(), v, vp.get());
        } else {
            if (ap->pts >= sound_zero) write(ap.get(), other->streams[a], to_sound, sound_zero);
            else av_packet_unref(ap.get());
            have_a = next(other.get(), a, ap.get());
        }
    }
    check(av_write_trailer(out.ctx), "the copy can't be finished");
    check(avio_closep(&out.ctx->pb), "the copy can't be finished");
    return fits ? ".mp4" : ".mkv";
}

std::vector<int> write_sample(const std::string& video, const std::string& file) {
    const auto in = open(video);
    const int v = find(in.get(), AVMEDIA_TYPE_VIDEO);
    if (v < 0) throw std::runtime_error("the copy has no video");
    Out out;
    check(avformat_alloc_output_context2(&out.ctx, nullptr, "matroska", file.c_str()), "the sample can't be made");
    AVStream* to = avformat_new_stream(out.ctx, nullptr);
    if (!to) throw std::runtime_error("the sample can't be made");
    check(avcodec_parameters_copy(to->codecpar, in->streams[v]->codecpar), "the sample can't be made");
    to->codecpar->codec_tag = 0;
    to->time_base = {1, 1000};
    check(avio_open(&out.ctx->pb, file.c_str(), AVIO_FLAG_WRITE), "the sample can't be written");
    check(avformat_write_header(out.ctx, nullptr), "the sample can't be written");
    std::vector<int> places;
    Owned<AVPacket> p(av_packet_alloc());
    for (int n = 0; av_read_frame(in.get(), p.get()) >= 0; av_packet_unref(p.get())) {
        if (p->stream_index != v) continue;
        if (p->flags & AV_PKT_FLAG_KEY) {
            p->pts = p->dts = av_rescale_q(static_cast<int64_t>(places.size()), {1, 1}, to->time_base);
            p->duration = 0;
            p->stream_index = to->index;
            p->pos = -1;
            check(av_write_frame(out.ctx, p.get()), "the sample can't be written");
            places.push_back(n);
        }
        ++n;
    }
    check(av_write_trailer(out.ctx), "the sample can't be finished");
    check(avio_closep(&out.ctx->pb), "the sample can't be finished");
    return places;
}

}  // namespace zm::redact
