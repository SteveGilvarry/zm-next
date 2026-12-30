// store: unified ZoneMinder-Next recorder. One muxer + one zm-api event-id
// handshake, three recording policies selected by "mode":
//
//   "continuous" — record everything, rotating a segment every max_secs at a
//                  keyframe boundary. Each segment is a ZM event (cause
//                  "continuous"). (Replaces the old store_filesystem.)
//   "event"      — keep a rolling pre-roll buffer; on a trigger event write one
//                  clip with pre_roll_sec before and post_roll_sec after the last
//                  trigger. Each clip is a ZM event (cause = the trigger). The
//                  classic NVR event clip. (Replaces the old store_event.)
//   "both"       — continuous segments, but a trigger during a segment sets that
//                  segment's cause and its VLM descriptions are captured. No
//                  second file (ZM "Mocord").
//
// Every recorded clip/segment participates in the event-id handshake with zm-api
// over the worker socket: on open it emits recording_opening{clip_token,trigger};
// zm-api replies assign_recording{clip_token,event_id,dir,video_name}, which we
// apply by renaming the in-progress file (same filesystem; the open fd keeps
// writing the same inode). On close it emits EventClip{event_id,path,...}. If no
// reply arrives the clip keeps store's own naming (fallback). See the handshake
// docs in docs/.
//
// Data flow:
//   on_frame (capture thread): (a) maintain rolling buffer (event mode) / drive
//   segment open+rotate (continuous), (b) write to the open clip, (c) ALWAYS
//   forward downstream via host->on_frame.
//   event callback (publisher thread): StreamMetadata -> codec params; trigger
//   events -> start/extend a clip (event/both); assign_recording -> stash for the
//   capture thread; description -> sidecar.
//
// Lifetime: state is leaked on stop() so an in-flight host callback never dangles.

#include "event_trigger.hpp"
#include "stream_choice.hpp"
#include "zm/alarm_cause.hpp"

#include <zm_plugin.h>
#include <nlohmann/json.hpp>

#ifdef __cplusplus
extern "C" {
#endif
#include <libavformat/avformat.h>
#include <libavutil/time.h>
#include <libavutil/avutil.h>
#include <libavcodec/avcodec.h>
#include <libavutil/base64.h>
#ifdef __cplusplus
}
#endif

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

enum class Mode { Continuous, Event, Both };

// ---------------------------------------------------------------------------
// Codec parameters learned from StreamMetadata host events.
// ---------------------------------------------------------------------------
struct VideoParams {
    bool valid = false;
    int codec_id = 0;
    int width = 0;
    int height = 0;
    int format = 0;
    int profile = 0;
    int level = 0;
    std::vector<uint8_t> extradata;
    bool same_as(const VideoParams& o) const {
        return codec_id == o.codec_id && width == o.width && height == o.height && extradata == o.extradata;
    }
};

struct AudioParams {
    bool valid = false;
    int codec_id = 0;
    int sample_rate = 0;
    int channels = 0;
    std::vector<uint8_t> extradata;
    bool same_as(const AudioParams& o) const {
        return valid == o.valid && codec_id == o.codec_id && sample_rate == o.sample_rate &&
               channels == o.channels && extradata == o.extradata;
    }
};

// Video timestamps that move back further than this between two packets are a new
// timeline (camera reconnected or its clock was set), not a slow frame.
constexpr int64_t kMaxStepBackUsec = 2000000;
// After a failed write or open, stream time before the next try.
constexpr int64_t kRetryUsec = 5000000;
// How far decode order may run ahead of display order (B-frames).
constexpr int64_t kMaxReorderUsec = 1000000;

// One buffered compressed packet (copied off the host buffer).
struct BufferedPacket {
    uint32_t stream_id = 0;
    uint32_t hw_type = 0;     // ZM_FRAME_COMPRESSED or ZM_FRAME_COMPRESSED_AUDIO
    bool keyframe = false;
    int64_t pts_usec = 0;
    std::vector<uint8_t> data;
};

// ---------------------------------------------------------------------------
// Plugin state. Leaked on stop() so an in-flight host callback never dangles.
// ---------------------------------------------------------------------------
struct StoreState {
    // Config.
    Mode mode = Mode::Continuous;
    std::string root;
    int monitor_id = 0;
    int max_secs = 300;                   // continuous: segment rotation length
    int64_t max_gap_usec = 10000000;      // a longer pause between two packets is a new timeline too
    int pre_roll_sec = 5;                 // event: seconds before the trigger
    int post_roll_sec = 10;               // event: seconds after the last trigger
    int max_buffer_sec = 15;              // event: rolling-buffer cap
    std::vector<std::string> trigger_types;
    bool record_audio = true;             // false: the files have no sound track

    // Host.
    zm_host_api_t* host = nullptr;
    void* host_ctx = nullptr;
    zm_plugin_t* plugin = nullptr;
    void* sub_handle = nullptr;

    // Lifetime gate for the host callback.
    std::atomic<bool> running{false};

    // Shared recording/buffer state — guarded by mtx (on_frame is on the capture
    // thread; the event callback is on the publisher thread).
    std::mutex mtx;

    // The one stream recorded (one muxer, one video track): stream_filter[0], or
    // the largest. While the camera's other streams are still connecting it is -1
    // and `held` keeps what arrives, so no video is lost to the wait.
    zm::StreamChoice choice{zm::StreamChoice::Prefer::Largest};
    int64_t stream = -1;
    std::vector<std::vector<uint8_t>> held;             // whole on_frame buffers
    std::map<uint32_t, std::map<std::string, json>> announced;   // StreamMetadata by stream, media
    bool other_stream_warned = false;

    VideoParams video;
    AudioParams audio;

    // Rolling pre-roll buffer (event mode only).
    std::deque<BufferedPacket> buffer;

    // Recording state.
    bool recording = false;
    int64_t last_trigger_usec = 0;
    std::atomic<bool> suppressed{false};  // `trigger off` is in force
    zm::CauseSummary why;                 // what triggered the open clip (guarded by mtx)
    bool warned_no_codec = false;

    // Open muxer.
    std::unique_ptr<AVFormatContext, decltype(&avformat_free_context)> fmt_ctx{
        nullptr, avformat_free_context};
    bool header_written = false;
    bool have_start = false;              // start_ts is set: the clip's first keyframe was written
    int64_t start_ts = 0;
    int64_t last_pts = 0;                 // latest video pts written, in display order
    int64_t last_video_dts = 0;           // relative to start_ts, as is last_audio_dts
    int64_t last_audio_dts = 0;
    std::string clip_error;               // why the open clip can't be written any more
    uint64_t bad_packets = 0;             // packets the muxer refused in this clip

    // Across clips.
    bool have_newest = false;
    int64_t newest_pts = 0;               // latest video pts received
    bool params_changed = false;          // codec parameters differ from the open clip's header
    bool retry_wait = false;              // the last open or write failed: not before retry_at
    int64_t retry_at = 0;
    bool resume_event = false;            // event mode: a clip was cut short; go on at the next keyframe
    std::string resume_cause;
    zm::CauseSummary resume_why;
    std::string cur_path;
    AVStream* video_stream = nullptr;
    AVStream* audio_stream = nullptr;

    // VLM "description" events captured during the current clip; written to a
    // sidecar JSON on close so recordings are searchable by description.
    std::vector<std::string> descriptions;

    // --- event-id assignment handshake with zm-api (via the worker socket) -----
    std::string current_clip_token;
    long current_event_id = 0;
    bool clip_assigned = false;
    int64_t frames_written = 0;
    std::string current_cause;            // "continuous" | trigger type

    // Pending assignment handed from the worker thread (event_cb) to the capture
    // thread (handle_frame). Guarded by its OWN leaf mutex so event_cb never takes
    // st->mtx while WorkerLink holds its lock (avoids a lock-order inversion).
    std::mutex assign_mtx;
    struct Assignment {
        bool valid = false;
        std::string clip_token;
        long event_id = 0;
        std::string dir;
        std::string video_name;
    };
    Assignment pending_assign;
};

struct StoreCtx {
    zm_host_api_t* host = nullptr;
    void* host_ctx = nullptr;
    StoreState* state = nullptr;
};

// ---------------------------------------------------------------------------
// Logging.
// ---------------------------------------------------------------------------
void slog(StoreState* st, zm_log_level_t level, const char* fmt, ...) {
    if (!st || !st->host || !st->host->log) return;
    va_list ap;
    va_start(ap, fmt);
    char buf[512];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    st->host->log(st->host_ctx, level, buf);
}

std::string get_default_root() {
#ifdef __APPLE__
    return "/Shared/zm/media";
#elif defined(_WIN32)
    return "C:/ZM/media";
#else
    return "/lib/zm/media";
#endif
}

Mode parse_mode(const std::string& s) {
    if (s == "event") return Mode::Event;
    if (s == "both") return Mode::Both;
    return Mode::Continuous;  // default
}

const char* mode_name(Mode m) {
    switch (m) {
        case Mode::Event: return "event";
        case Mode::Both: return "both";
        default: return "continuous";
    }
}

// "{root}/{YYYY-MM-DD}/event-Monitor-{stream}-{HH-MM-SS}.mkv" — store's own
// naming, used as the recording target until zm-api assigns the ZM-tree path.
std::string make_clip_path(const std::string& root, int monitor_id,
                           uint32_t stream_id, std::time_t t) {
    std::tm tm = *std::localtime(&t);
    char dir[512];
    std::snprintf(dir, sizeof(dir), "%s/%04d-%02d-%02d",
                  root.c_str(), tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    char name[256];
    std::snprintf(name, sizeof(name), "event-Monitor-%d-%u-%02d-%02d-%02d.mkv",
                  monitor_id, stream_id, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return std::string(dir) + "/" + std::string(name);
}

std::vector<uint8_t> b64_decode(const std::string& b64) {
    std::vector<uint8_t> out;
    if (b64.empty()) return out;
    size_t max_out = (b64.size() * 3) / 4 + 1;
    std::vector<uint8_t> tmp(max_out);
    int n = av_base64_decode(tmp.data(), b64.c_str(), (int)max_out);
    if (n > 0) {
        tmp.resize(n);
        out = std::move(tmp);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Rolling buffer (event mode): append + keyframe-aligned trim. Caller holds mtx.
// ---------------------------------------------------------------------------
void buffer_append(StoreState* st, const zm_frame_hdr_t* hdr,
                   const uint8_t* payload) {
    BufferedPacket bp;
    bp.stream_id = hdr->stream_id;
    bp.hw_type = hdr->hw_type;
    bp.keyframe = (hdr->flags & 1u) != 0;
    bp.pts_usec = (int64_t)hdr->pts_usec;
    bp.data.assign(payload, payload + hdr->bytes);
    st->buffer.push_back(std::move(bp));

    int window_sec = st->pre_roll_sec + 2;
    if (window_sec > st->max_buffer_sec) window_sec = st->max_buffer_sec;
    if (window_sec < 1) window_sec = 1;
    const int64_t window_usec = (int64_t)window_sec * 1000000;

    const int64_t newest = st->buffer.back().pts_usec;
    const int64_t cutoff = newest - window_usec;

    size_t drop_before = 0;
    bool found = false;
    for (size_t i = 0; i < st->buffer.size(); ++i) {
        const auto& pk = st->buffer[i];
        if (pk.pts_usec > cutoff) break;
        if (pk.hw_type == (uint32_t)ZM_FRAME_COMPRESSED && pk.keyframe) {
            drop_before = i;
            found = true;
        }
    }
    if (found) {
        for (size_t i = 0; i < drop_before; ++i)
            st->buffer.pop_front();
    }

    const int64_t hard_cutoff = newest - (int64_t)st->max_buffer_sec * 1000000;
    while (st->buffer.size() > 1 && st->buffer.front().pts_usec < hard_cutoff) {
        bool keyframe_ahead = false;
        for (size_t i = 1; i < st->buffer.size(); ++i) {
            if (st->buffer[i].hw_type == (uint32_t)ZM_FRAME_COMPRESSED &&
                st->buffer[i].keyframe) {
                keyframe_ahead = true;
                break;
            }
        }
        if (!keyframe_ahead) break;
        st->buffer.pop_front();
    }
}

// ---------------------------------------------------------------------------
// Muxer open / write / close. Caller holds mtx.
// ---------------------------------------------------------------------------
bool open_clip(StoreState* st, uint32_t stream_id, std::time_t t) {
    if (!st->video.valid) {
        if (!st->warned_no_codec) {
            slog(st, ZM_LOG_WARN,
                 "store: recording requested before StreamMetadata known; "
                 "waiting for codec params");
            st->warned_no_codec = true;
        }
        return false;
    }

    st->cur_path = make_clip_path(st->root, st->monitor_id, stream_id, t);
    std::error_code ec;
    fs::create_directories(fs::path(st->cur_path).parent_path(), ec);
    // 1-second filename resolution: disambiguate same-second segments.
    if (fs::exists(st->cur_path)) {
        const std::string stem = st->cur_path.substr(0, st->cur_path.size() - 4);
        for (int n = 2;; ++n) {
            std::string cand = stem + "-" + std::to_string(n) + ".mkv";
            if (!fs::exists(cand)) { st->cur_path = cand; break; }
        }
    }

    AVFormatContext* ctx = nullptr;
    if (avformat_alloc_output_context2(&ctx, nullptr, "matroska",
                                       st->cur_path.c_str()) < 0 || !ctx) {
        slog(st, ZM_LOG_ERROR, "store: alloc output ctx failed for %s",
             st->cur_path.c_str());
        return false;
    }
    st->fmt_ctx.reset(ctx);

    int opened = avio_open(&ctx->pb, st->cur_path.c_str(), AVIO_FLAG_WRITE);
    if (opened == AVERROR(ENOENT)) {
        // Another worker moved its clip and removed the empty directory just now.
        fs::create_directories(fs::path(st->cur_path).parent_path(), ec);
        opened = avio_open(&ctx->pb, st->cur_path.c_str(), AVIO_FLAG_WRITE);
    }
    if (opened < 0) {
        slog(st, ZM_LOG_ERROR, "store: avio_open failed for %s",
             st->cur_path.c_str());
        st->fmt_ctx.reset();
        return false;
    }

    AVStream* vst = avformat_new_stream(ctx, nullptr);
    if (!vst) {
        slog(st, ZM_LOG_ERROR, "store: could not create video stream");
        avio_closep(&ctx->pb);
        st->fmt_ctx.reset();
        return false;
    }
    vst->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    vst->codecpar->codec_id = (enum AVCodecID)st->video.codec_id;
    vst->codecpar->width = st->video.width;
    vst->codecpar->height = st->video.height;
    vst->codecpar->format = st->video.format;
    vst->codecpar->profile = st->video.profile;
    vst->codecpar->level = st->video.level;
    if (!st->video.extradata.empty()) {
        uint8_t* ed = (uint8_t*)av_mallocz(st->video.extradata.size() +
                                           AV_INPUT_BUFFER_PADDING_SIZE);
        if (ed) {
            memcpy(ed, st->video.extradata.data(), st->video.extradata.size());
            vst->codecpar->extradata = ed;
            vst->codecpar->extradata_size = (int)st->video.extradata.size();
        }
    }
    vst->time_base = AVRational{1, 1000000};
    vst->avg_frame_rate = AVRational{25, 1};
    vst->r_frame_rate = vst->avg_frame_rate;
    st->video_stream = vst;

    st->audio_stream = nullptr;
    if (st->audio.valid) {
        AVStream* ast = avformat_new_stream(ctx, nullptr);
        if (ast) {
            ast->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
            ast->codecpar->codec_id = (enum AVCodecID)st->audio.codec_id;
            ast->codecpar->sample_rate = st->audio.sample_rate;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
            av_channel_layout_default(
                &ast->codecpar->ch_layout,
                st->audio.channels > 0 ? st->audio.channels : 1);
#else
            ast->codecpar->channels = st->audio.channels;
            ast->codecpar->channel_layout = av_get_default_channel_layout(
                st->audio.channels > 0 ? st->audio.channels : 1);
#endif
            if (!st->audio.extradata.empty()) {
                uint8_t* ed = (uint8_t*)av_mallocz(st->audio.extradata.size() +
                                                   AV_INPUT_BUFFER_PADDING_SIZE);
                if (ed) {
                    memcpy(ed, st->audio.extradata.data(),
                           st->audio.extradata.size());
                    ast->codecpar->extradata = ed;
                    ast->codecpar->extradata_size =
                        (int)st->audio.extradata.size();
                }
            }
            ast->time_base = AVRational{1, 1000000};
            st->audio_stream = ast;
        }
    }

    // Our decode times start below zero when there are B-frames. Matroska stores
    // display times only, so they must not shift the whole clip.
    ctx->avoid_negative_ts = AVFMT_AVOID_NEG_TS_DISABLED;
    int ret = avformat_write_header(ctx, nullptr);
    if (ret < 0) {
        char eb[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(ret, eb, sizeof(eb));
        slog(st, ZM_LOG_ERROR, "store: write_header failed: %s", eb);
        avio_closep(&ctx->pb);
        st->fmt_ctx.reset();
        st->video_stream = nullptr;
        st->audio_stream = nullptr;
        return false;
    }

    st->header_written = true;
    st->have_start = false;
    st->start_ts = st->last_pts = 0;
    st->clip_error.clear();
    st->bad_packets = 0;
    st->params_changed = false;
    st->frames_written = 0;
    slog(st, ZM_LOG_INFO, "store: opened clip %s", st->cur_path.c_str());
    return true;
}

std::string av_error_text(int err) {
    char eb[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(err, eb, sizeof(eb));
    return eb;
}

// Write one packet to the open clip. False when the file can't be written any
// more (full disk, unmounted share); st->clip_error then says why.
bool write_packet(StoreState* st, uint32_t hw_type, bool keyframe,
                  int64_t pts_usec, const uint8_t* data, size_t bytes) {
    if (!st->header_written || !st->fmt_ctx) return true;
    const bool audio = hw_type == (uint32_t)ZM_FRAME_COMPRESSED_AUDIO;
    AVStream* target = audio ? st->audio_stream : st->video_stream;
    if (!target) return true;

    // A clip starts at a video keyframe; nothing before it can be shown.
    if (!st->have_start) {
        if (audio || !keyframe) return true;
        st->have_start = true;
        st->start_ts = st->last_pts = pts_usec;
        st->last_video_dts = -kMaxReorderUsec;
        st->last_audio_dts = 0;
    }
    const int64_t rel = pts_usec - st->start_ts;
    if (rel < 0) return true;
    // Audio from another timeline: the video packet that follows ends the clip.
    if (audio && (pts_usec > st->last_pts + st->max_gap_usec || pts_usec < st->last_pts - st->max_gap_usec)) return true;

    // Packets come in decode order carrying display times, which go up and down
    // when there are B-frames. The muxer also wants a decode time that never goes
    // down and is never later than the display time.
    int64_t dts;
    if (audio) {
        dts = std::max(st->last_audio_dts, rel);
    } else {
        const int64_t newest = std::max(st->last_pts - st->start_ts, rel);
        dts = std::min(rel, std::max(st->last_video_dts, newest - kMaxReorderUsec));
    }

    AVPacket* pkt = av_packet_alloc();
    if (!pkt) return true;
    if (av_new_packet(pkt, (int)bytes) < 0) {
        av_packet_free(&pkt);
        return true;
    }
    memcpy(pkt->data, data, bytes);
    pkt->pts = av_rescale_q(audio ? dts : rel, AVRational{1, 1000000}, target->time_base);
    pkt->dts = av_rescale_q(dts, AVRational{1, 1000000}, target->time_base);
    pkt->stream_index = target->index;
    if (keyframe || audio) pkt->flags |= AV_PKT_FLAG_KEY;

    // Not the interleaving call: it holds packets back until every track has one,
    // so a quiet microphone would keep video out of the file.
    const int ret = av_write_frame(st->fmt_ctx.get(), pkt);
    av_packet_free(&pkt);
    if (st->fmt_ctx->pb && st->fmt_ctx->pb->error < 0) {
        st->clip_error = av_error_text(st->fmt_ctx->pb->error);
        return false;
    }
    if (ret < 0) {
        // One refused packet doesn't spoil the file.
        if (++st->bad_packets == 1 || st->bad_packets % 500 == 0)
            slog(st, ZM_LOG_ERROR, "store: write_frame failed: %s (%llu packets in this clip)",
                 av_error_text(ret).c_str(), (unsigned long long)st->bad_packets);
        return true;
    }
    if (audio) {
        st->last_audio_dts = dts;
    } else {
        st->last_video_dts = dts;
        st->last_pts = std::max(st->last_pts, pts_usec);
        ++st->frames_written;
    }
    return true;
}

// Tell zm-api that video is not being saved.
void publish_failure(StoreState* st, const std::string& path, const std::string& error) {
    slog(st, ZM_LOG_ERROR, "store: recording failed, trying again in %d s: %s: %s",
         (int)(kRetryUsec / 1000000), path.c_str(), error.c_str());
    if (!st->host || !st->host->publish_evt) return;
    const json ev = {{"type", "recording_failed"}, {"path", path}, {"error", error},
                     {"retry_in_sec", kRetryUsec / 1000000}};
    st->host->publish_evt(st->host_ctx, ev.dump(-1, ' ', false, json::error_handler_t::replace).c_str());
}

void close_clip(StoreState* st) {
    if (!st->fmt_ctx) return;
    if (st->header_written) {
        av_write_trailer(st->fmt_ctx.get());
    }
    if (st->fmt_ctx->pb) {
        avio_flush(st->fmt_ctx->pb);
        if (st->clip_error.empty() && st->fmt_ctx->pb->error < 0)
            st->clip_error = av_error_text(st->fmt_ctx->pb->error);
        const int ret = avio_closep(&st->fmt_ctx->pb);
        if (st->clip_error.empty() && ret < 0) st->clip_error = av_error_text(ret);
    }

    int64_t duration = st->last_pts - st->start_ts;
    std::string path = st->cur_path;
    long ev_id = st->current_event_id;       // captured before the reset below
    int64_t frames = st->frames_written;
    std::string cause = st->current_cause;
    const std::string error = st->clip_error;
    st->fmt_ctx.reset();
    st->header_written = false;
    st->have_start = false;
    st->clip_error.clear();
    st->video_stream = nullptr;
    st->audio_stream = nullptr;
    st->recording = false;
    st->start_ts = 0;
    st->last_pts = 0;
    st->frames_written = 0;
    st->current_clip_token.clear();
    st->current_event_id = 0;
    st->clip_assigned = false;
    st->current_cause.clear();

    // Sidecar JSON next to the clip — the VLM descriptions captured during the
    // event, so recordings are searchable/greppable by what was seen.
    {
        json side;
        side["clip"] = fs::path(path).filename().string();
        side["path"] = path;
        side["duration_usec"] = duration;
        side["cause"] = cause;
        if (!st->why.empty()) {
            side["alarm_cause"] = st->why.cause();
            side["labels"] = st->why.labels();
            side["zones"] = st->why.zones();
            side["max_score"] = st->why.max_score();
        }
        side["descriptions"] = json::array();
        std::string joined;
        for (const auto& d : st->descriptions) {
            try {
                json dj = json::parse(d);
                side["descriptions"].push_back(dj);
                if (dj.contains("text") && dj["text"].is_string()) {
                    if (!joined.empty()) joined += " | ";
                    joined += dj["text"].get<std::string>();
                }
            } catch (const std::exception&) { /* skip malformed */ }
        }
        side["text"] = joined;
        const std::string side_path = path + ".json";
        std::ofstream f(side_path);
        f << side.dump(2, ' ', false, json::error_handler_t::replace);
        f.close();
        if (f) slog(st, ZM_LOG_INFO, "store: wrote sidecar %s (%zu descriptions)",
                    side_path.c_str(), st->descriptions.size());
        else slog(st, ZM_LOG_WARN, "store: could not write sidecar %s", side_path.c_str());
    }
    st->descriptions.clear();

    if (st->host && st->host->publish_evt) {
        // recording_saved: echo zm-api's assigned event_id (0 if unassigned), the
        // final path, cause, duration in seconds, and the video frame count.
        json ev = {{"event", "EventClip"},
                   {"event_id", ev_id},
                   {"path", path},
                   {"cause", cause},
                   {"duration", duration / 1e6},
                   {"frames", frames}};
        if (!error.empty()) ev["error"] = error;   // the file is cut short
        // What triggered it over the whole clip, as ZoneMinder words it. Absent
        // for a continuous segment nothing triggered.
        if (!st->why.empty()) {
            ev["alarm_cause"] = st->why.cause();
            ev["labels"] = st->why.labels();
            ev["zones"] = st->why.zones();
            ev["max_score"] = st->why.max_score();
            ev["triggers"] = st->why.triggers();
        }
        st->host->publish_evt(st->host_ctx, ev.dump().c_str());
    }
    slog(st, ZM_LOG_INFO,
         "store: closed clip %s (event_id=%ld, cause=%s, duration=%.2fs, frames=%lld)",
         path.c_str(), ev_id, cause.c_str(), duration / 1e6, (long long)frames);
}

bool write_preroll(StoreState* st) {
    for (const auto& pk : st->buffer) {
        if (!write_packet(st, pk.hw_type, pk.keyframe, pk.pts_usec, pk.data.data(),
                          pk.data.size()))
            return false;
    }
    return true;
}

// Close the open clip early. An event clip still inside its post-roll goes on in
// a new clip at the next keyframe. Caller holds mtx.
void cut_clip(StoreState* st) {
    if (st->mode == Mode::Event) {
        st->resume_event = true;
        st->resume_cause = st->current_cause;
        st->resume_why = st->why;
    }
    close_clip(st);
}

// The open clip can't be written any more: close it, say so, and wait a little
// before the next one. Caller holds mtx.
void fail_clip(StoreState* st) {
    const std::string path = st->cur_path, error = st->clip_error;
    cut_clip(st);
    st->retry_wait = true;
    st->retry_at = st->newest_pts + kRetryUsec;
    publish_failure(st, path, error);
}

// ---------------------------------------------------------------------------
// Recording open + event-id handshake.
// ---------------------------------------------------------------------------
// Open a recording (segment or event clip) and start the zm-api event-id
// handshake. `cause` is the ZM event cause ("continuous" or the trigger type).
// Caller holds mtx.
bool open_recording(StoreState* st, uint32_t stream_id, const std::string& cause,
                    bool with_preroll) {
    // Shared by every store node in the worker: zm-api answers by token.
    static std::atomic<uint64_t> clip_seq{0};
    if (st->retry_wait) {
        if (st->newest_pts < st->retry_at) return false;
        st->retry_wait = false;
    }
    std::time_t wall = std::time(nullptr);
    if (!open_clip(st, stream_id, wall)) {
        if (st->video.valid) {
            st->retry_wait = true;
            st->retry_at = st->newest_pts + kRetryUsec;
            publish_failure(st, st->cur_path, "could not open the file");
        }
        return false;
    }
    st->recording = true;
    st->resume_event = false;
    st->descriptions.clear();
    st->why.clear();
    st->current_cause = cause;
    st->current_clip_token = std::to_string(st->monitor_id) + "-" +
                             std::to_string((long long)wall) + "-" +
                             std::to_string(++clip_seq);
    st->current_event_id = 0;
    st->clip_assigned = false;

    const bool written = !with_preroll || write_preroll(st);

    // Ask zm-api to allocate the ZM event id + target path.
    if (st->host && st->host->publish_evt) {
        // The file starts at the first keyframe of the pre-roll, not now.
        const int64_t before = st->have_start ? st->newest_pts - st->start_ts : 0;
        json req = {{"event", "RecordingOpening"},
                    {"clip_token", st->current_clip_token},
                    {"trigger", cause},
                    {"pre_roll_sec", std::max<int64_t>(before, 0) / 1e6}};
        st->host->publish_evt(st->host_ctx, req.dump().c_str());
    }
    slog(st, ZM_LOG_INFO, "store: recording_opening token=%s cause=%s",
         st->current_clip_token.c_str(), cause.c_str());
    if (!written) fail_clip(st);
    return written;
}

// Apply a pending event-id assignment from zm-api: rename the in-progress clip
// from store's own-naming path to zm-api's target. The open avio fd keeps writing
// the same inode after rename (POSIX, same filesystem); a cross-filesystem move
// fails and we keep the own-naming file as a fallback. Caller holds mtx.
void apply_pending_assignment(StoreState* st) {
    if (st->clip_assigned || !st->recording) return;
    StoreState::Assignment a;
    {
        std::lock_guard<std::mutex> lk(st->assign_mtx);
        if (!st->pending_assign.valid) return;
        if (st->pending_assign.clip_token != st->current_clip_token) return;
        a = st->pending_assign;
        st->pending_assign.valid = false;
    }
    st->current_event_id = a.event_id;
    st->clip_assigned = true;
    if (a.dir.empty() || a.video_name.empty()) return;  // id only, keep own naming

    std::error_code ec;
    fs::create_directories(a.dir, ec);
    const std::string target = a.dir + "/" + a.video_name;
    fs::rename(st->cur_path, target, ec);
    if (ec) {
        slog(st, ZM_LOG_WARN,
             "store: could not move clip to %s (%s); keeping %s",
             target.c_str(), ec.message().c_str(), st->cur_path.c_str());
    } else {
        slog(st, ZM_LOG_INFO, "store: assigned event_id=%ld, clip -> %s",
             a.event_id, target.c_str());
        fs::remove(fs::path(st->cur_path).parent_path(), ec);   // only if it is empty now
        st->cur_path = target;
    }
}

// The recorded stream's StreamMetadata -> codec params. Caller holds mtx.
void apply_params(StoreState* st, const json& j) {
    if (j.value("media", std::string()) == "audio") {
        if (!st->record_audio) return;
        AudioParams ap;
        ap.codec_id = j.value("codec_id", 0);
        ap.sample_rate = j.value("sample_rate", 0);
        ap.channels = j.value("channels", 0);
        ap.extradata = b64_decode(j.value("extradata", std::string()));
        ap.valid = true;
        if (!ap.same_as(st->audio)) st->params_changed = true;
        st->audio = ap;
        slog(st, ZM_LOG_INFO, "store: audio metadata codec_id=%d rate=%d ch=%d",
             ap.codec_id, ap.sample_rate, ap.channels);
    } else {
        VideoParams vp;
        vp.codec_id = j.value("codec_id", 0);
        vp.width = j.value("width", 0);
        vp.height = j.value("height", 0);
        vp.format = j.value("pix_fmt", 0);
        vp.profile = j.value("profile", 0);
        vp.level = j.value("level", 0);
        vp.extradata = b64_decode(j.value("extradata", std::string()));
        vp.valid = true;
        if (!vp.same_as(st->video)) {
            st->params_changed = true;
            if (st->video.valid) st->buffer.clear();   // pre-roll in the old format
        }
        st->video = vp;
        slog(st, ZM_LOG_INFO, "store: video metadata codec_id=%d %dx%d",
             vp.codec_id, vp.width, vp.height);
    }
}

// Record stream `id` from here on. A clip of another stream ends. Caller holds mtx.
void use_stream(StoreState* st, int64_t id) {
    if (id == st->stream) return;
    if (st->recording) cut_clip(st);
    st->stream = id;
    st->buffer.clear();
    st->video = {};
    st->audio = {};
    st->other_stream_warned = false;
    slog(st, ZM_LOG_INFO, "store: recording stream %lld", static_cast<long long>(id));
    for (const auto& [media, j] : st->announced[static_cast<uint32_t>(id)]) apply_params(st, j);
}

// Caller holds mtx. The next frame acts on a changed choice.
void handle_stream_metadata(StoreState* st, const json& j) {
    const uint32_t sid = j.value("stream_id", 0u);
    const std::string media = j.value("media", std::string());
    if (media != "audio")
        st->choice.announced(sid, j.value("width", 0), j.value("height", 0), j.value("streams", 0),
                             av_gettime_relative());
    st->announced[sid][media] = j;
    if (st->stream == static_cast<int64_t>(sid)) apply_params(st, j);
}

void handle_event(StoreState* st, const char* json_event) {
    const json j = json::parse(json_event);

    // Inbound control command from zm-api, re-published on the bus by zm-core.
    // Stash under the leaf lock (NOT st->mtx) so it never blocks capture nor nests
    // st->mtx under WorkerLink's lock; handle_frame applies it on the capture thread.
    if (j.contains("cmd")) {
        if (j["cmd"] == "assign_recording") {
            std::lock_guard<std::mutex> lk(st->assign_mtx);
            st->pending_assign = StoreState::Assignment{
                /*valid=*/true,
                j.value("clip_token", std::string()),
                static_cast<long>(j.value("event_id", 0)),
                j.value("dir", std::string()),
                j.value("video_name", std::string())};
        }
        return;
    }

    if (j.value("event", std::string()) == "StreamMetadata") {
        std::lock_guard<std::mutex> lk(st->mtx);
        handle_stream_metadata(st, j);
        return;
    }

    std::string type;
    if (j.contains("type") && j["type"].is_string())
        type = j["type"].get<std::string>();

    // Capture VLM scene descriptions that land during an active clip.
    if (type == "description") {
        std::lock_guard<std::mutex> lk(st->mtx);
        if (st->recording) st->descriptions.push_back(json_event);
        return;
    }

    // The worker's `trigger off` command: ignore triggers until it is lifted. A
    // clip that is already open runs out its post-roll.
    if (type == "trigger_suppress") {
        st->suppressed.store(j.value("active", false));
        return;
    }

    // Continuous mode ignores triggers; segments are time-driven (handle_frame).
    if (st->mode == Mode::Continuous) return;
    // A forced alarm ("trigger") always records, whatever trigger_types says.
    const bool forced = type == "trigger";
    if (!forced && (!zm::storeevent::is_trigger(st->trigger_types, type) || zm::nothing_moved(j))) return;
    if (st->suppressed.load()) return;
    // The forced alarm names its own cause (ZoneMinder's "Forced Web" and so on).
    const json trigger_ev = j;
    if (forced) type = j.value("cause", std::string("Forced"));

    std::lock_guard<std::mutex> lk(st->mtx);
    const int64_t now_usec = st->newest_pts;

    auto note = [&] {
        if (forced) st->why.add_forced(type, trigger_ev.value("score", 0));
        else st->why.add(trigger_ev);
    };

    if (st->mode == Mode::Both) {
        // Continuous file is (or will be) recording; a trigger just sets the
        // segment's cause (and its descriptions are captured above).
        if (st->recording) { st->current_cause = type; note(); }
        st->last_trigger_usec = now_usec;
        return;
    }

    // Event mode: a trigger starts a clip (writing pre-roll) or extends post-roll.
    if (!st->recording) {
        // The clip is named after the recorded stream, not the one the
        // trigger came from.
        const int64_t rec = st->stream;
        open_recording(st, rec < 0 ? 0u : static_cast<uint32_t>(rec), type, /*with_preroll=*/true);
    }
    note();
    st->last_trigger_usec = now_usec;
    // The disk isn't taking clips right now: start this one when it does.
    if (!st->recording && st->video.valid) {
        st->resume_event = true;
        st->resume_cause = type;
        st->resume_why = st->why;
    }
}

// Commands and events can carry anything; a malformed one must not throw through
// the event bus into whoever published it.
void event_cb(void* user, const char* json_event) {
    auto* st = static_cast<StoreState*>(user);
    if (!st || !st->running.load(std::memory_order_acquire) || !json_event)
        return;
    try {
        handle_event(st, json_event);
    } catch (const std::exception& e) {
        slog(st, ZM_LOG_WARN, "store: ignored a malformed event: %s", e.what());
    }
}

// ---------------------------------------------------------------------------
// Frame handling — capture thread.
// ---------------------------------------------------------------------------
void forward_downstream(StoreState* st, const void* buf, size_t size) {
    if (st->host && st->host->on_frame)
        st->host->on_frame(st->host_ctx, buf, size);
}

// Continuous/both: drive segment open + keyframe-aligned rotation. Caller holds
// mtx. Returns once the muxer is ready (or not yet) for this frame.
void drive_continuous(StoreState* st, const zm_frame_hdr_t* hdr) {
    const bool is_video = hdr->hw_type == (uint32_t)ZM_FRAME_COMPRESSED;
    const bool keyframe = (hdr->flags & 1u) != 0;
    if (!st->recording) {
        // Lazily open on the first video keyframe once codec params are known, so
        // the segment starts decodable and no orphan empty file is left.
        if (is_video && keyframe && st->video.valid)
            open_recording(st, hdr->stream_id, "continuous", /*with_preroll=*/false);
        return;
    }
    // Rotate at a keyframe boundary once the segment reaches max_secs, or when the
    // picture changed and the file's header no longer describes it.
    if (is_video && keyframe && st->have_start) {
        int64_t elapsed = ((int64_t)hdr->pts_usec - st->start_ts) / 1000000;
        if (elapsed >= st->max_secs || st->params_changed) {
            close_clip(st);
            open_recording(st, hdr->stream_id, "continuous", /*with_preroll=*/false);
        }
    }
}

// Event mode: open the clip that carries on after one was cut short, and cut one
// whose header no longer fits. Caller holds mtx.
void drive_event(StoreState* st, const zm_frame_hdr_t* hdr) {
    if (hdr->hw_type != (uint32_t)ZM_FRAME_COMPRESSED || !(hdr->flags & 1u)) return;
    if (st->recording && st->have_start && st->params_changed) cut_clip(st);
    if (st->recording || !st->resume_event) return;
    if ((int64_t)hdr->pts_usec - st->last_trigger_usec > (int64_t)st->post_roll_sec * 1000000) {
        st->resume_event = false;
        return;
    }
    const zm::CauseSummary why = st->resume_why;
    if (open_recording(st, hdr->stream_id, st->resume_cause, /*with_preroll=*/false)) {
        st->why = why;
        st->resume_event = false;
    }
}

// Follow the video's clock. When it jumps, the open clip ends there: its length
// is then the time that was recorded, and rotation keeps working. Caller holds mtx.
void follow_timeline(StoreState* st, int64_t pts) {
    const int64_t step = pts - st->newest_pts;
    if (st->have_newest) {
        if (step >= -kMaxStepBackUsec && step <= st->max_gap_usec) {
            st->newest_pts = std::max(st->newest_pts, pts);
            return;
        }
        slog(st, ZM_LOG_WARN, "store: video time jumped by %.1f s; starting a new clip", step / 1e6);
        if (st->recording) cut_clip(st);
        st->buffer.clear();
    }
    // The post-roll that is left still applies, also for a trigger that came before
    // the first picture and was noted at 0.
    st->last_trigger_usec += step;
    st->retry_at += step;
    st->have_newest = true;
    st->newest_pts = pts;
}

// One packet of the recorded stream. Caller holds mtx.
void record_packet(StoreState* st, const zm_frame_hdr_t* hdr, const uint8_t* payload) {
    const bool is_video = hdr->hw_type == (uint32_t)ZM_FRAME_COMPRESSED;
    if (is_video) follow_timeline(st, (int64_t)hdr->pts_usec);

    if (st->mode == Mode::Event) {
        // (a) keep the rolling pre-roll buffer.
        buffer_append(st, hdr, payload);
        drive_event(st, hdr);
        // (b) if recording, apply any assignment, write, check post-roll.
        if (st->recording) {
            apply_pending_assignment(st);
            const bool written = write_packet(st, hdr->hw_type, (hdr->flags & 1u) != 0,
                                              (int64_t)hdr->pts_usec, payload, hdr->bytes);
            int64_t since = (int64_t)hdr->pts_usec - st->last_trigger_usec;
            if (!written)
                fail_clip(st);
            else if (is_video && since > (int64_t)st->post_roll_sec * 1000000)
                close_clip(st);
        }
    } else {
        // continuous / both: open + rotate segments, write every frame.
        drive_continuous(st, hdr);
        if (st->recording) {
            apply_pending_assignment(st);
            if (!write_packet(st, hdr->hw_type, (hdr->flags & 1u) != 0,
                              (int64_t)hdr->pts_usec, payload, hdr->bytes))
                fail_clip(st);
        }
    }
}

// Media from the recorded stream only. Triggers are about the camera, not a
// stream, so they don't come through here: motion on the sub stream records the
// main. Caller holds mtx.
void take_packet(StoreState* st, const void* buf, size_t size) {
    const auto record = [st](const void* frame) {
        const auto* hdr = static_cast<const zm_frame_hdr_t*>(frame);
        if (st->stream != static_cast<int64_t>(hdr->stream_id)) return false;
        record_packet(st, hdr, static_cast<const uint8_t*>(frame) + sizeof(zm_frame_hdr_t));
        return true;
    };
    const uint32_t sid = static_cast<const zm_frame_hdr_t*>(buf)->stream_id;
    const int64_t want = st->choice.for_frame(sid, av_gettime_relative());
    if (want < 0) {
        const auto* bytes = static_cast<const uint8_t*>(buf);
        st->held.emplace_back(bytes, bytes + size);
        return;
    }
    use_stream(st, want);
    for (const auto& frame : st->held) record(frame.data());
    st->held = {};
    if (record(buf) || st->other_stream_warned) return;
    st->other_stream_warned = true;
    slog(st, ZM_LOG_INFO,
         "store: not recording stream %u; this node records stream %lld. Set stream_filter to "
         "choose, and add a store node per stream to record several.",
         sid, static_cast<long long>(want));
}

void handle_frame(zm_plugin_t* plugin, const void* buf, size_t size) {
    auto* ctx = static_cast<StoreCtx*>(plugin->instance);
    if (!ctx || !ctx->state || !buf) return;
    StoreState* st = ctx->state;

    if (size > 0 && static_cast<const char*>(buf)[0] == '{') {
        forward_downstream(st, buf, size);
        return;
    }
    if (size < sizeof(zm_frame_hdr_t)) {
        forward_downstream(st, buf, size);
        return;
    }

    const zm_frame_hdr_t* hdr = static_cast<const zm_frame_hdr_t*>(buf);
    bool is_video = hdr->hw_type == (uint32_t)ZM_FRAME_COMPRESSED;
    bool is_audio = hdr->hw_type == (uint32_t)ZM_FRAME_COMPRESSED_AUDIO && st->record_audio;

    if ((is_video || is_audio) && hdr->bytes > 0 &&
        size >= sizeof(zm_frame_hdr_t) + hdr->bytes) {
        std::lock_guard<std::mutex> lk(st->mtx);
        take_packet(st, buf, size);
    }

    forward_downstream(st, buf, size);
}

// ---------------------------------------------------------------------------
// Lifecycle.
// ---------------------------------------------------------------------------
int handle_start(zm_plugin_t* plugin, zm_host_api_t* host, void* host_ctx,
                 const char* json_cfg) {
    zm_plugin_set_log_context(host, host_ctx);

    auto* st = new StoreState();  // leaked on stop (see StoreCtx)
    st->host = host;
    st->host_ctx = host_ctx;
    st->plugin = plugin;

    try {
        auto j = json::parse(json_cfg ? json_cfg : "{}");
        st->mode = parse_mode(j.value("mode", std::string("continuous")));
        st->root = j.value("root", get_default_root());
        st->monitor_id = j.value("monitor_id", 0);
        if (j.value("allow_unmasked", false))
            slog(st, ZM_LOG_WARN, "store: allow_unmasked is set; this node may record video no privacy mask touched");
        st->record_audio = j.value("record_audio", true);
        st->max_secs = j.value("max_secs", 300);
        st->max_gap_usec = j.value("max_gap_secs", int64_t{10}) * 1000000;
        st->pre_roll_sec = j.value("pre_roll_sec", 5);
        st->post_roll_sec = j.value("post_roll_sec", 10);
        st->max_buffer_sec = j.value("max_buffer_sec", 15);
        if (j.contains("trigger_types") && j["trigger_types"].is_array()) {
            for (const auto& t : j["trigger_types"])
                if (t.is_string()) st->trigger_types.push_back(t.get<std::string>());
        }
        // One stream per node. The schema caps stream_filter at one entry; a
        // pipeline file that skips configure validation gets its first entry.
        if (j.contains("stream_filter") && j["stream_filter"].is_array() &&
            !j["stream_filter"].empty() && j["stream_filter"][0].is_number_unsigned()) {
            st->stream = j["stream_filter"][0].get<uint32_t>();
            st->choice.set(static_cast<uint32_t>(st->stream));
            if (j["stream_filter"].size() > 1)
                slog(st, ZM_LOG_WARN, "store: stream_filter lists %zu streams; recording only stream %lld",
                     j["stream_filter"].size(), static_cast<long long>(st->stream));
        }
    } catch (...) {
        slog(st, ZM_LOG_ERROR, "store: invalid config JSON");
        delete st;
        return -1;
    }
    if (st->max_buffer_sec < st->pre_roll_sec)
        st->max_buffer_sec = st->pre_roll_sec + 2;

    st->running.store(true, std::memory_order_release);

    if (host && host->subscribe_evt)
        st->sub_handle = host->subscribe_evt(host_ctx, &event_cb, st);

    auto* ctx = new StoreCtx{host, host_ctx, st};
    plugin->instance = ctx;

    slog(st, ZM_LOG_INFO,
         "store: started mode=%s root=%s max_secs=%d pre_roll=%d post_roll=%d",
         mode_name(st->mode), st->root.c_str(), st->max_secs,
         st->pre_roll_sec, st->post_roll_sec);
    return 0;
}

void handle_stop(zm_plugin_t* plugin) {
    if (!plugin || !plugin->instance) return;
    auto* ctx = static_cast<StoreCtx*>(plugin->instance);
    StoreState* st = ctx->state;

    if (st) {
        if (ctx->host && ctx->host->unsubscribe_evt)
            ctx->host->unsubscribe_evt(ctx->host_ctx, st->sub_handle);
        st->running.store(false, std::memory_order_release);

        std::lock_guard<std::mutex> lk(st->mtx);
        if (st->recording || st->fmt_ctx) close_clip(st);
    }

    delete ctx;  // `st` is intentionally leaked so a late callback can't dangle.
    plugin->instance = nullptr;
}

}  // namespace

extern "C" ZM_PLUGIN_EXPORT void zm_plugin_init(
    zm_plugin_t* plugin) {
    if (!plugin) return;
    plugin->version = ZM_PLUGIN_ABI_VERSION;
    plugin->type = ZM_PLUGIN_STORE;
    plugin->instance = nullptr;
    plugin->start = handle_start;
    plugin->stop = handle_stop;
    plugin->on_frame = handle_frame;
}
