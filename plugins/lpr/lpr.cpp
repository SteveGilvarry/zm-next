// lpr: licence plate reader.
//
// Follows each tracked vehicle, finds and reads its plate in the full-size
// frame, and combines the reads over the whole visit. Sends:
//   lpr         every plate in a frame, read or not (privacy_mask, overlay)
//   plate_read  once per visit, as soon as a plate is certain
//   plate_pass  once per visit, when the vehicle has gone
// and, with log_dir set, keeps a daily log with pictures.
//
// Place it below decode_ffmpeg, which must be below the tracker:
//   capture -> decode_detect -> tracker (class_gated: false) -> decode_ffmpeg -> lpr
//
// Frames are always passed on unchanged. This file only does the config and the
// host's calls; engine.cpp has the work.

#include "engine.hpp"

#include "../privacy_mask/frame_size.hpp"
#include "zm_plugin.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

using nlohmann::json;
namespace privacy = zm::privacy;   // frame sizes are worked out as privacy_mask does

namespace {

struct Reader {
    std::unique_ptr<zm::lpr::PlateModels> models;
    std::optional<zm::lpr::PassLog> log;
    std::optional<zm::lpr::Engine> engine;
};

// Shared with the event callback and leaked on stop, so that a callback already
// on its way never touches freed memory. The reader itself is freed.
struct Shared {
    std::mutex mutex;
    Reader* reader = nullptr;   // null once stopped
    privacy::SizeBook sizes;
    std::vector<int> streams;   // empty accepts all
};

struct Ctx {
    zm_host_api_t* host = nullptr;
    void* host_ctx = nullptr;
    void* subscription = nullptr;
    Shared* shared = nullptr;           // null: only pass frames on
    std::unique_ptr<Reader> reader;
    privacy::Size configured;
    bool size_error = false, frame_error = false;
    // Time spent, reported on stop.
    uint64_t frames = 0;
    double total_ms = 0, worst_ms = 0;
};

bool wanted(const std::vector<int>& streams, int id) {
    return streams.empty() || std::find(streams.begin(), streams.end(), id) != streams.end();
}

void on_event(Shared* s, const char* text) {
    if (!text || (!std::strstr(text, "tracked_detection") && !std::strstr(text, "DecodedFormat"))) return;
    try {
        const json e = json::parse(text);
        if (!e.is_object()) return;
        const int stream = e.value("stream_id", 0);
        std::lock_guard<std::mutex> lock(s->mutex);
        if (!s->reader || !wanted(s->streams, stream)) return;
        if (e.value("event", std::string()) == "DecodedFormat") {
            s->sizes.announce(stream, {e.value("width", 0), e.value("height", 0)});
        } else if (e.value("type", std::string()) == "tracked_detection") {
            // Believed only for a frame it fits exactly.
            s->sizes.announce(stream, {e.value("frame_w", 0), e.value("frame_h", 0)});
            s->reader->engine->on_tracked(e);
        }
    } catch (const std::exception&) {
        // Not an event this plugin understands.
    }
}

// Throws std::exception on a config that can't work.
void configure(Ctx& ctx, const char* text) {
    const json cfg = json::parse(text && *text ? text : "{}");
    ctx.configured = {cfg.value("frame_width", 0), cfg.value("frame_height", 0)};

    zm::lpr::EngineConfig engine;
    std::string error;
    engine.patterns = zm::lpr::expand_formats(cfg.value("formats", std::vector<std::string>()), error);
    if (!error.empty()) throw std::runtime_error(error);
    engine.watchlist = cfg.value("watchlist", std::vector<std::string>());
    engine.min_score = cfg.value("conf_threshold", .4f);
    const auto find_in = cfg.value("find_in", std::string("vehicles"));
    if (find_in != "vehicles" && find_in != "frame") throw std::runtime_error("find_in must be vehicles or frame");
    engine.whole_frame = find_in == "frame";
    if (const auto line = cfg.value("line", std::vector<std::vector<float>>()); !line.empty()) {
        if (line.size() != 2 || line[0].size() != 2 || line[1].size() != 2 || line[0] == line[1])
            throw std::runtime_error("line must be two different points, [[x, y], [x, y]], in percent of the picture");
        engine.line = {line[0][0], line[0][1], line[1][0], line[1][1]};
    }
    const auto streams = cfg.value("stream_filter", std::vector<int>());

    auto reader = std::make_unique<Reader>();
    const auto detector = cfg.value("detector_model_path", std::string());
    const auto ocr = cfg.value("ocr_model_path", std::string());
    if (detector.empty() || ocr.empty()) throw std::runtime_error("detector_model_path and ocr_model_path must both be set");
    reader->models = zm::lpr::load_plate_models(detector, ocr, cfg.value("ep", std::string("cpu")), error);
    if (!reader->models) throw std::runtime_error(error);

    const auto log_dir = cfg.value("log_dir", std::string());
    if (!log_dir.empty()) {
        reader->log.emplace(log_dir, std::max(1, cfg.value("keep_days", 30)));
        if (cfg.value("allow_unmasked", false))
            ZM_LOG_WARN("lpr: allow_unmasked is set; logged pictures may show what a privacy mask hides");
    }
    auto* host = ctx.host;
    auto* host_ctx = ctx.host_ctx;
    reader->engine.emplace(engine, *reader->models, reader->log ? &*reader->log : nullptr,
                           zm::lpr::EngineOut{
                               [host, host_ctx](const json& e) {
                                   if (host && host->publish_evt) host->publish_evt(host_ctx, e.dump().c_str());
                               },
                               [](const std::string& w) { ZM_LOG_WARN("lpr: %s", w.c_str()); }});

    // Last, so that a config error leaves neither set.
    auto shared = std::make_unique<Shared>();
    shared->reader = reader.get();
    shared->streams = streams;
    ctx.reader = std::move(reader);
    ctx.shared = shared.release();
    ZM_LOG_INFO("lpr: looking for plates in %s, %zu plate layouts, log %s", find_in.c_str(), engine.patterns.size(),
                log_dir.empty() ? "off" : "on");
}

int lpr_start(zm_plugin_t* plugin, zm_host_api_t* host, void* host_ctx, const char* json_cfg) {
    auto* ctx = new Ctx;
    ctx->host = host;
    ctx->host_ctx = host_ctx;
    zm_plugin_set_log_context(host, host_ctx);
    plugin->instance = ctx;
    try {
        configure(*ctx, json_cfg);
    } catch (const std::exception& e) {
        ZM_LOG_ERROR("lpr: not reading plates, only passing frames on: %s", e.what());
        return 0;
    }
    if (host && host->subscribe_evt)
        ctx->subscription = host->subscribe_evt(
            host_ctx, [](void* user, const char* text) { on_event(static_cast<Shared*>(user), text); }, ctx->shared);
    return 0;
}

void lpr_stop(zm_plugin_t* plugin) {
    auto* ctx = static_cast<Ctx*>(plugin ? plugin->instance : nullptr);
    if (!ctx) return;
    if (ctx->shared) {
        if (ctx->subscription && ctx->host->unsubscribe_evt) ctx->host->unsubscribe_evt(ctx->host_ctx, ctx->subscription);
        {
            std::lock_guard<std::mutex> lock(ctx->shared->mutex);
            ctx->shared->reader = nullptr;
        }
        ctx->reader->engine->stop();
        if (ctx->frames)
            ZM_LOG_INFO("lpr: %llu frames, %.1f ms each, %.0f ms at worst", static_cast<unsigned long long>(ctx->frames),
                        ctx->total_ms / static_cast<double>(ctx->frames), ctx->worst_ms);
    }
    delete ctx;
    plugin->instance = nullptr;
}

void look(Ctx& ctx, const void* buf, size_t size) {
    if (!ctx.shared || !buf || size <= sizeof(zm_frame_hdr_t)) return;
    zm_frame_hdr_t hdr;
    std::memcpy(&hdr, buf, sizeof hdr);
    const bool yuv = hdr.hw_type == ZM_FRAME_YUV420P;
    if (!yuv && hdr.hw_type != ZM_FRAME_RGB24) return;
    const int stream = static_cast<int>(hdr.stream_id);
    if (!wanted(ctx.shared->streams, stream)) return;

    privacy::Size frame;
    {
        std::lock_guard<std::mutex> lock(ctx.shared->mutex);
        frame = ctx.shared->sizes.resolve(stream, yuv ? privacy::Layout::Yuv420p : privacy::Layout::Rgb24,
                                          size - sizeof hdr, ctx.configured);
    }
    if (!frame.valid()) {
        if (!ctx.size_error)
            ZM_LOG_ERROR("lpr: can't tell the size of stream %d's frames (%zu bytes); set frame_width and frame_height",
                         stream, size - sizeof hdr);
        ctx.size_error = true;
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    if (ctx.reader->engine->on_frame(stream, hdr.pts_usec,
                                     {static_cast<const uint8_t*>(buf) + sizeof hdr, frame.w, frame.h, yuv}))
        zm_frame_analysed(ctx.host, ctx.host_ctx);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    ++ctx.frames;
    ctx.total_ms += ms;
    ctx.worst_ms = std::max(ctx.worst_ms, ms);
}

void lpr_on_frame(zm_plugin_t* plugin, const void* buf, size_t size) {
    auto* ctx = static_cast<Ctx*>(plugin ? plugin->instance : nullptr);
    if (!ctx) return;
    try {
        look(*ctx, buf, size);
    } catch (const std::exception& e) {
        if (!ctx->frame_error) ZM_LOG_ERROR("lpr: %s", e.what());
        ctx->frame_error = true;
    }
    if (ctx->host && ctx->host->on_frame) ctx->host->on_frame(ctx->host_ctx, buf, size);
}

}  // namespace

extern "C" ZM_PLUGIN_EXPORT void zm_plugin_init(zm_plugin_t* plugin) {
    if (!plugin) return;
    plugin->version = 1;
    plugin->type = ZM_PLUGIN_DETECT;
    plugin->instance = nullptr;
    plugin->start = lpr_start;
    plugin->stop = lpr_stop;
    plugin->on_frame = lpr_on_frame;
}
