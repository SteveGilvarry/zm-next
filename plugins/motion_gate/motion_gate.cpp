// motion_gate: a lightweight motion pre-filter for the AI cascade.
//
// Diffs downsampled luma between frames and, when "gate" is enabled, only forwards
// frames downstream while motion is active (plus a cooldown), and one now and then
// while it is not ("probe_interval"). It also stays open when a detector below has seen
// something it isn't sure of and asks for another look (`look_again`). Placed before an
// expensive stage (e.g. detect_onnx) it means YOLO only runs when something moves.
// It is a pass-through PROCESS plugin: GPU-surface frames and unknown formats are
// forwarded untouched (gating needs CPU luma).

#include "motion_diff.hpp"
#include "../decode_detect/pace.hpp"

#include <zm_plugin.h>
#include <nlohmann/json.hpp>

#include <string>
#include <vector>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>

using json = nlohmann::json;

namespace {

// How to find something that moves; measured in docs/Performance.md. Between two pictures
// of 30 a second, somebody small or far away changes too little.
constexpr double kLooks = 5;    // a second
constexpr int kMoverCells = 3;  // samples, of which this gate takes fewer than decode_detect

struct MotionGateCtx {
    zm_host_api_t* host = nullptr;
    void* hostCtx = nullptr;

    // Config.
    int frameWidth = 0;
    int frameHeight = 0;
    int step = 4;                 // downscale factor
    int pixelThreshold = 20;      // per-sample luma delta to count as "changed"
    int minChanged = 0;           // changed samples needed anywhere to declare motion; 0 = something that moves
    int cooldownFrames = 15;      // keep the gate open this long after last motion
    bool gate = true;             // hard-gate downstream (drop static frames)
    bool motionEvents = true;     // publish a "motion" event for each frame that moved
    double probeInterval = 0;     // pass a frame on after this many seconds without one; 0 = never
    std::vector<int> streamFilter;

    // State.
    zm::motiongate::Reference reference;
    zm::gate::Pace pace;          // of the looks for something that moves
    zm::motion::Movers movers;
    double lastPassed = -1;       // when a frame last went downstream, in seconds; -1 = none yet
    uint64_t frameCount = 0;
    uint64_t gateOpenUntil = 0;   // forward while frameCount <= this
    // Set on the detector's thread. Leaked on stop, as an event may still be on its way in.
    std::atomic<bool>* lookAgain = new std::atomic<bool>(false);
    void* sub = nullptr;
};

void forwardFrame(MotionGateCtx* ctx, const void* buf, size_t size) {
    if (ctx && ctx->host && ctx->host->on_frame)
        ctx->host->on_frame(ctx->hostCtx, buf, size);
}

bool fmt_from_hw_type(uint32_t hw_type, zm::motiongate::PixFmt& out) {
    switch (hw_type) {
        case ZM_FRAME_RGB24:     out = zm::motiongate::PixFmt::RGB24;   return true;
        case ZM_FRAME_GRAYSCALE: out = zm::motiongate::PixFmt::GRAY8;   return true;
        case ZM_FRAME_YUV420P:   out = zm::motiongate::PixFmt::YUV420P; return true;
        default: return false;  // compressed or GPU surface — can't gate on CPU luma
    }
}

// A detector below has found something in too few pictures to be sure of it. That was
// often the last picture before the gate shut, or one let through while nothing moves.
void on_event(void* user, const char* text) {
    if (!text || !std::strstr(text, "\"look_again\"")) return;   // cheap: this hears every event
    const auto ev = json::parse(text, nullptr, false);
    if (ev.is_object() && ev.value("look_again", json()) == true) *static_cast<std::atomic<bool>*>(user) = true;
}

int motion_gate_start(zm_plugin_t* plugin, zm_host_api_t* host, void* host_ctx,
                      const char* json_cfg) {
    auto* ctx = new MotionGateCtx();
    ctx->host = host;
    ctx->hostCtx = host_ctx;
    zm_plugin_set_log_context(host, host_ctx);
    try {
        auto j = json::parse(json_cfg ? json_cfg : "{}");
        ctx->frameWidth = j.value("frame_width", 0);
        ctx->frameHeight = j.value("frame_height", 0);
        ctx->step = std::max(1, j.value("downscale", 4));
        ctx->pixelThreshold = j.value("pixel_threshold", 20);
        ctx->minChanged = j.value("min_changed_pixels", 0);
        ctx->cooldownFrames = j.value("cooldown_frames", 15);
        ctx->gate = j.value("gate", true);
        ctx->motionEvents = j.value("motion_events", true);
        ctx->probeInterval = j.value("probe_interval", 0.0);
        ctx->reference = zm::motiongate::Reference(ctx->minChanged > 0 ? j.value("background_seconds", 0.0) : 0);
        ctx->pace = zm::gate::Pace(ctx->minChanged > 0 ? 0 : kLooks);
        if (j.contains("stream_filter") && j["stream_filter"].is_array())
            for (const auto& s : j["stream_filter"]) ctx->streamFilter.push_back(s.get<int>());
    } catch (const std::exception& e) {
        ZM_LOG_ERROR("motion_gate: failed to parse config: %s", e.what());
    }
    ZM_LOG_INFO("motion_gate: gate=%d downscale=%d pixel_thr=%d min_changed=%d cooldown=%d",
                ctx->gate ? 1 : 0, ctx->step, ctx->pixelThreshold, ctx->minChanged,
                ctx->cooldownFrames);
    if (ctx->gate && host && host->subscribe_evt) ctx->sub = host->subscribe_evt(host_ctx, on_event, ctx->lookAgain);
    plugin->instance = ctx;
    return 0;
}

void motion_gate_stop(zm_plugin_t* plugin) {
    if (!plugin || !plugin->instance) return;
    auto* ctx = static_cast<MotionGateCtx*>(plugin->instance);
    if (ctx->sub && ctx->host->unsubscribe_evt) ctx->host->unsubscribe_evt(ctx->hostCtx, ctx->sub);
    delete ctx;
    plugin->instance = nullptr;
}

void motion_gate_on_frame(zm_plugin_t* plugin, const void* buf, size_t size) {
    auto* ctx = static_cast<MotionGateCtx*>(plugin->instance);
    if (!ctx || !buf || size < sizeof(zm_frame_hdr_t)) { forwardFrame(ctx, buf, size); return; }

    const auto* hdr = static_cast<const zm_frame_hdr_t*>(buf);
    zm::motiongate::PixFmt fmt;
    if (!fmt_from_hw_type(hdr->hw_type, fmt)) { forwardFrame(ctx, buf, size); return; }

    if (!ctx->streamFilter.empty() &&
        std::find(ctx->streamFilter.begin(), ctx->streamFilter.end(),
                  static_cast<int>(hdr->stream_id)) == ctx->streamFilter.end()) {
        forwardFrame(ctx, buf, size);
        return;
    }

    const int w = ctx->frameWidth, h = ctx->frameHeight;
    const size_t need = (fmt == zm::motiongate::PixFmt::RGB24)
                            ? static_cast<size_t>(w) * h * 3
                            : static_cast<size_t>(w) * h;  // luma plane is enough
    if (w <= 0 || h <= 0 || size < sizeof(zm_frame_hdr_t) + need) {
        forwardFrame(ctx, buf, size);  // can't analyze; don't drop
        return;
    }

    zm_frame_analysed(ctx->host, ctx->hostCtx);
    const double now = static_cast<double>(hdr->pts_usec) / 1e6;
    if (ctx->pace.due(now)) {
        const uint8_t* payload = static_cast<const uint8_t*>(buf) + sizeof(zm_frame_hdr_t);
        std::vector<uint8_t> cur;
        int dw = 0, dh = 0;
        zm::motiongate::downsample_luma(payload, fmt, w, h, ctx->step, cur, dw, dh);
        const int changed = ctx->reference.changed(cur, ctx->pixelThreshold, now);
        const bool moved = ctx->minChanged > 0 ? changed >= ctx->minChanged
                                               : !ctx->movers.find(ctx->reference.mask(), dw, dh, kMoverCells).empty();
        if (moved) {
            ctx->gateOpenUntil = ctx->frameCount + static_cast<uint64_t>(ctx->cooldownFrames);
            if (ctx->motionEvents && ctx->host && ctx->host->publish_evt) {
                json evt;
                evt["type"] = "motion";
                evt["stream_id"] = hdr->stream_id;
                evt["changed"] = changed;
                evt["pts_usec"] = hdr->pts_usec;
                ctx->host->publish_evt(ctx->hostCtx, evt.dump().c_str());
            }
        }
    }

    if (ctx->lookAgain->exchange(false))
        ctx->gateOpenUntil = std::max(ctx->gateOpenUntil, ctx->frameCount + static_cast<uint64_t>(ctx->cooldownFrames));

    bool open = !ctx->gate || (ctx->frameCount <= ctx->gateOpenUntil);
    ++ctx->frameCount;
    // The clock going back (a looping file, a camera that restarted) counts as time passed.
    if (!open && ctx->probeInterval > 0)
        open = ctx->lastPassed < 0 || now < ctx->lastPassed || now - ctx->lastPassed >= ctx->probeInterval;
    if (!open) return;
    ctx->lastPassed = now;
    forwardFrame(ctx, buf, size);
}

}  // namespace

extern "C" ZM_PLUGIN_EXPORT void zm_plugin_init(zm_plugin_t* plugin) {
    if (!plugin) return;
    plugin->version = 1;
    plugin->type = ZM_PLUGIN_PROCESS;
    plugin->instance = nullptr;
    plugin->start = motion_gate_start;
    plugin->stop = motion_gate_stop;
    plugin->on_frame = motion_gate_on_frame;
}
