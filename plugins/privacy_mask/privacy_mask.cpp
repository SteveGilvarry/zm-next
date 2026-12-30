// privacy_mask: permanently obscure regions in DECODED frames.
//
// A PROCESS plugin for GDPR / privacy compliance: blur, pixelate, or black out
// regions so they are masked everywhere downstream — in recording, live
// streaming and any later analysis alike.
//
// Two kinds of region for live video, usable together:
//   - static  `regions`: fixed polygons (windows, a neighbour's property, a
//             public footpath). Place AFTER decode and BEFORE detect/encode so
//             detection never sees them either.
//   - dynamic `dynamic`: whatever the detectors found on this frame — people,
//             faces, number plates — from "detection", "tracked_detection",
//             "face" and "lpr" events. Place DOWNSTREAM of those detectors
//             (and before encode/store/output): detectors publish their event
//             before forwarding the frame, so the boxes for frame N are already
//             here when frame N arrives. See dynamic_mask.hpp.
//
// And for a recording, not a camera:
//   - `plan`: a file that says what to cover on each frame, worked out by
//             zm-redact from a first pass over the whole recording. See mask_plan.hpp.
//
// It masks uncompressed CPU frames (RGB24, GRAYSCALE, YUV420P) matching the
// optional stream filter. Compressed packets and other streams are forwarded
// unchanged; a compressed stream cannot be masked, so the node belongs below a
// decoder. A frame it cannot mask, such as a GPU surface, is dropped unless
// on_size_mismatch is "pass".
//
// FRAME SIZE: a decoded frame has no dimensions in its header. The plugin takes
// them from the decoder's DecodedFormat event for the stream, or from
// frame_width / frame_height, whichever accounts for the frame's byte count
// (frame_size.hpp). With `units: "percent"` the regions then land in the same
// place on any stream. A frame whose size cannot be worked out is blacked out
// whole by default (`on_size_mismatch`), because passing it unmasked is the
// worse failure for a privacy feature.
// It NEVER mutates the caller's buffer: the [hdr][payload] is copied
// into a local vector, masking is applied to the copy, and the copy is forwarded.
//
// LIFETIME of the dynamic state mirrors analytics_rules/tracker: it is a raw
// leaked pointer passed as the subscribe_evt `user`; stop() unsubscribes, then
// flips `running` so an in-flight callback no-ops, and never frees it.

#include "dynamic_mask.hpp"
#include "frame_size.hpp"
#include "mask_plan.hpp"
#include "mask_util.hpp"

#include <zm_plugin.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>
#include <algorithm>
#include <cstdint>
#include <cstring>

using json = nlohmann::json;

namespace {

enum class MaskMode { Black, Blur, Pixelate };

constexpr uint64_t kStatsEvery = 500;

// Dynamic masking state, shared with the event callback. Leaked on stop.
struct DynamicState {
    std::atomic<bool> running{false};
    void* subHandle = nullptr;

    // Config (immutable after start).
    std::unordered_set<std::string> sources;   // event types to take boxes from
    std::unordered_set<std::string> classes;   // detection labels; empty = all
    float minConfidence = 0.25f;
    float padding = 0.15f;
    bool personHead = false;                   // mask only the top of person boxes
    float headFraction = 0.3f;

    std::mutex mutex;
    zm::privacy::BoxStore store;

    explicit DynamicState(uint64_t holdUsec) : store(holdUsec) {}
};

// Frame sizes announced by decoders, shared with the event callback. Leaked on
// stop, like DynamicState.
struct SizeState {
    std::atomic<bool> running{false};
    void* subHandle = nullptr;
    std::mutex mutex;
    zm::privacy::SizeBook book;
};

void onSizeEvent(SizeState* st, const char* msg) {
    if (!st || !msg || !st->running.load() || !std::strstr(msg, "DecodedFormat")) return;
    json j;
    try { j = json::parse(msg); } catch (const std::exception&) { return; }
    if (!j.is_object() || j.value("event", std::string()) != "DecodedFormat") return;
    std::lock_guard<std::mutex> lock(st->mutex);
    st->book.announce(j.value("stream_id", 0), {j.value("width", 0), j.value("height", 0)});
}

struct PrivacyMaskCtx {
    zm_host_api_t* host = nullptr;
    void* hostCtx = nullptr;

    // Config.
    int frameWidth = 0;
    int frameHeight = 0;
    MaskMode mode = MaskMode::Black;
    int blurSize = 16;
    std::vector<int> streamFilter;
    std::vector<std::vector<zm::privacy::Pt>> regions;   // as configured
    bool percent = false;                      // regions are 0-100 of the frame
    bool blackOnMismatch = true;               // unknown frame size: black the frame, don't pass it
    DynamicState* dyn = nullptr;               // null = dynamic masking off
    std::optional<zm::privacy::MaskPlan> plan; // what to cover on each frame of a recording
    SizeState* sizes = nullptr;

    // Regions in pixels of the last frame size seen (on_frame thread only).
    zm::privacy::Size fitted;
    std::vector<std::vector<zm::privacy::Pt>> fittedRegions;
    uint64_t framesBlacked = 0;

    // Stats (on_frame thread only).
    uint64_t framesSeen = 0, framesMasked = 0, boxesMasked = 0;
};

// Take the boxes this event contributes and store them for its (stream, pts).
void onDynamicEvent(DynamicState* st, const char* msg) {
    if (!st || !msg || !st->running.load()) return;
    json j;
    try { j = json::parse(msg); } catch (const std::exception&) { return; }
    if (!j.is_object()) return;
    const std::string type = j.value("type", std::string());
    if (!st->sources.count(type)) return;

    const char* listKey = (type == "face") ? "faces" : (type == "lpr") ? "plates" : "detections";
    if (!j.contains(listKey) || !j[listKey].is_array()) return;

    std::vector<zm::privacy::Box> boxes;
    for (const auto& d : j[listKey]) {
        if (!d.is_object() || !d.contains("bbox") || !d["bbox"].is_array() || d["bbox"].size() < 4)
            continue;
        const auto& b = d["bbox"];
        zm::privacy::Box box{b[0].get<float>(), b[1].get<float>(), b[2].get<float>(), b[3].get<float>(),
                             j.value("frame_w", 0.0f), j.value("frame_h", 0.0f)};
        if (type == "detection" || type == "tracked_detection") {
            // Faces and plates are always masked when their source is enabled: a
            // recogniser's similarity or an OCR confidence says nothing about
            // whether the region is identifying. Object detections are filtered.
            const std::string label = d.value("label", std::string());
            if (!st->classes.empty() && !st->classes.count(label)) continue;
            if (d.value("confidence", 1.0f) < st->minConfidence) continue;
            if (st->personHead && label == "person") box = zm::privacy::head_of(box, st->headFraction);
        }
        boxes.push_back(box);
    }
    if (boxes.empty()) return;

    std::lock_guard<std::mutex> lock(st->mutex);
    st->store.add(j.value("stream_id", 0), j.value("pts_usec", uint64_t{0}), boxes);
}

void forwardFrame(PrivacyMaskCtx* ctx, const void* buf, size_t size) {
    if (ctx && ctx->host && ctx->host->on_frame)
        ctx->host->on_frame(ctx->hostCtx, buf, size);
}

enum class FrameKind { Maskable, Compressed, Unmaskable };

FrameKind classify(uint32_t hw_type, zm::privacy::Layout& layout) {
    switch (hw_type) {
        case ZM_FRAME_RGB24:     layout = zm::privacy::Layout::Rgb24;   return FrameKind::Maskable;
        case ZM_FRAME_GRAYSCALE: layout = zm::privacy::Layout::Gray;    return FrameKind::Maskable;
        case ZM_FRAME_YUV420P:   layout = zm::privacy::Layout::Yuv420p; return FrameKind::Maskable;
        case ZM_FRAME_COMPRESSED:
        case ZM_FRAME_COMPRESSED_AUDIO: return FrameKind::Compressed;
        default:                 return FrameKind::Unmaskable;   // GPU surfaces and anything unknown
    }
}

// Mask one plane of `channels` bytes per pixel. `fill` is what black means on
// this plane: 0 for RGB, gray and luma, 128 for chroma.
void maskPlane(MaskMode mode, uint8_t* px, int w, int h, int channels,
               const std::vector<zm::privacy::Rect>& rects,
               const std::vector<std::vector<zm::privacy::Pt>>& polys, int blurSize, uint8_t fill) {
    for (const auto& r : rects) {
        switch (mode) {
            case MaskMode::Black:    zm::privacy::black_rect(px, w, h, channels, r, fill); break;
            case MaskMode::Pixelate: zm::privacy::pixelate_rect(px, w, h, channels, r, blurSize); break;
            case MaskMode::Blur:     zm::privacy::blur_rect(px, w, h, channels, r, blurSize); break;
        }
    }
    for (const auto& poly : polys) {
        switch (mode) {
            case MaskMode::Black:    zm::privacy::black_region(px, w, h, channels, poly, fill); break;
            case MaskMode::Pixelate: zm::privacy::pixelate_region(px, w, h, channels, poly, blurSize); break;
            case MaskMode::Blur:     zm::privacy::blur_region(px, w, h, channels, poly, blurSize); break;
        }
    }
}

int privacy_mask_start(zm_plugin_t* plugin, zm_host_api_t* host, void* host_ctx,
                       const char* json_cfg) {
    auto* ctx = new PrivacyMaskCtx();
    ctx->host = host;
    ctx->hostCtx = host_ctx;
    zm_plugin_set_log_context(host, host_ctx);
    try {
        auto j = json::parse(json_cfg ? json_cfg : "{}");
        ctx->frameWidth = j.value("frame_width", 0);
        ctx->frameHeight = j.value("frame_height", 0);
        ctx->blurSize = std::max(1, j.value("blur_size", 16));
        ctx->percent = j.value("units", std::string("pixels")) == "percent";
        ctx->blackOnMismatch = j.value("on_size_mismatch", std::string("black")) != "pass";

        const std::string mode = j.value("mode", std::string("black"));
        if (mode == "blur") ctx->mode = MaskMode::Blur;
        else if (mode == "pixelate") ctx->mode = MaskMode::Pixelate;
        else ctx->mode = MaskMode::Black;

        if (j.contains("stream_filter") && j["stream_filter"].is_array())
            for (const auto& s : j["stream_filter"])
                ctx->streamFilter.push_back(s.get<int>());

        if (j.contains("regions")) {
            // Every region must be drawable as given: one left out would show
            // what it is there to hide.
            for (const auto& poly : j["regions"].get<std::vector<json>>()) {
                std::vector<zm::privacy::Pt> pts;
                for (const auto& pt : poly.get<std::vector<std::vector<float>>>()) {
                    if (pt.size() < 2) throw std::runtime_error("a region point needs x and y");
                    pts.push_back({pt[0], pt[1]});
                }
                if (pts.size() < 3) throw std::runtime_error("a region needs at least 3 points");
                ctx->regions.push_back(std::move(pts));
            }
        }

        if (j.contains("dynamic") && j["dynamic"].is_object() &&
            j["dynamic"].value("enabled", true)) {
            const auto& d = j["dynamic"];
            const double holdMs = std::max(0.0, d.value("hold_ms", 400.0));
            auto* st = new DynamicState(static_cast<uint64_t>(holdMs * 1000.0));
            std::vector<std::string> sources = {"detection", "tracked_detection", "face", "lpr"};
            if (d.contains("sources") && d["sources"].is_array())
                sources = d["sources"].get<std::vector<std::string>>();
            st->sources.insert(sources.begin(), sources.end());
            std::vector<std::string> classes = {"person"};
            if (d.contains("classes") && d["classes"].is_array())
                classes = d["classes"].get<std::vector<std::string>>();
            st->classes.insert(classes.begin(), classes.end());
            st->minConfidence = d.value("min_confidence", st->minConfidence);
            st->padding = std::max(0.0f, d.value("padding", st->padding));
            st->personHead = d.value("person_region", std::string("body")) == "head";
            st->headFraction = d.value("head_fraction", st->headFraction);
            ctx->dyn = st;
        }
        if (const auto file = j.value("plan", std::string()); !file.empty()) {
            std::ifstream in(file);
            if (!in) throw std::runtime_error("the plan can't be opened");
            ctx->plan = zm::privacy::MaskPlan::read(in);
            ctx->blackOnMismatch = true;   // a planned frame never passes as it is
        }
    } catch (const std::exception& e) {
        // No instance: the core stops the pipeline, and no frame passes here.
        ZM_LOG_ERROR("privacy_mask: not starting, the config is malformed: %s", e.what());
        delete ctx->dyn;
        delete ctx;
        return -1;
    }

    if (host && host->subscribe_evt) {
        ctx->sizes = new SizeState();
        ctx->sizes->running.store(true);
        ctx->sizes->subHandle = host->subscribe_evt(
            host_ctx,
            [](void* user, const char* evt) { onSizeEvent(static_cast<SizeState*>(user), evt); },
            ctx->sizes);
    }
    if (ctx->dyn && host && host->subscribe_evt) {
        ctx->dyn->running.store(true);
        ctx->dyn->subHandle = host->subscribe_evt(
            host_ctx,
            [](void* user, const char* evt) { onDynamicEvent(static_cast<DynamicState*>(user), evt); },
            ctx->dyn);
    }

    const char* modeName = ctx->mode == MaskMode::Blur ? "blur"
                          : ctx->mode == MaskMode::Pixelate ? "pixelate" : "black";
    ZM_LOG_INFO("privacy_mask: regions=%zu (%s) dynamic=%s mode=%s blur_size=%d dims=%dx%d on_size_mismatch=%s",
                ctx->regions.size(), ctx->percent ? "percent" : "pixels", ctx->dyn ? "on" : "off", modeName,
                ctx->blurSize, ctx->frameWidth, ctx->frameHeight, ctx->blackOnMismatch ? "black" : "pass");
    plugin->instance = ctx;
    return 0;
}

void logStats(PrivacyMaskCtx* ctx, const char* when) {
    if (!ctx->dyn) return;
    ZM_LOG_INFO("privacy_mask stats (%s): frames=%llu masked=%llu boxes=%llu", when,
                (unsigned long long)ctx->framesSeen, (unsigned long long)ctx->framesMasked,
                (unsigned long long)ctx->boxesMasked);
}

void privacy_mask_stop(zm_plugin_t* plugin) {
    if (!plugin || !plugin->instance) return;
    auto* ctx = static_cast<PrivacyMaskCtx*>(plugin->instance);
    if (ctx->dyn) {
        logStats(ctx, "final");
        if (ctx->host && ctx->host->unsubscribe_evt)
            ctx->host->unsubscribe_evt(ctx->hostCtx, ctx->dyn->subHandle);
        ctx->dyn->running.store(false);   // intentionally leaked, see top of file
    }
    if (ctx->sizes) {
        if (ctx->host && ctx->host->unsubscribe_evt)
            ctx->host->unsubscribe_evt(ctx->hostCtx, ctx->sizes->subHandle);
        ctx->sizes->running.store(false);   // leaked for the same reason
    }
    delete ctx;
    plugin->instance = nullptr;
}

void privacy_mask_on_frame(zm_plugin_t* plugin, const void* buf, size_t size) {
    auto* ctx = static_cast<PrivacyMaskCtx*>(plugin->instance);
    if (!ctx || !buf || size < sizeof(zm_frame_hdr_t)) {
        forwardFrame(ctx, buf, size);
        return;
    }

    const auto* hdr = static_cast<const zm_frame_hdr_t*>(buf);

    zm::privacy::Layout layout = zm::privacy::Layout::Rgb24;
    const FrameKind kind = classify(hdr->hw_type, layout);
    if (kind == FrameKind::Compressed || (ctx->regions.empty() && !ctx->dyn && !ctx->plan)) {
        forwardFrame(ctx, buf, size);  // audio and compressed video pass; or nothing to do
        return;
    }

    if (!ctx->streamFilter.empty() &&
        std::find(ctx->streamFilter.begin(), ctx->streamFilter.end(),
                  static_cast<int>(hdr->stream_id)) == ctx->streamFilter.end()) {
        forwardFrame(ctx, buf, size);
        return;
    }

    if (kind == FrameKind::Unmaskable) {
        // Pixels that are not in host memory cannot be masked or blacked here.
        if (ctx->framesBlacked++ == 0)
            ZM_LOG_ERROR("privacy_mask: stream %u frame type %u cannot be masked (decode to rgb24, gray or "
                         "yuv420p in host memory); %s", hdr->stream_id, hdr->hw_type,
                         ctx->blackOnMismatch ? "dropping these frames" : "passing frames UNMASKED");
        if (!ctx->blackOnMismatch) forwardFrame(ctx, buf, size);
        return;
    }

    const size_t payload = size - sizeof(zm_frame_hdr_t);
    zm::privacy::Size fs;
    if (ctx->sizes) {
        std::lock_guard<std::mutex> lock(ctx->sizes->mutex);
        fs = ctx->sizes->book.resolve(static_cast<int>(hdr->stream_id), layout, payload,
                                      {ctx->frameWidth, ctx->frameHeight});
    } else {
        fs = zm::privacy::SizeBook().resolve(0, layout, payload, {ctx->frameWidth, ctx->frameHeight});
    }
    if (!fs.valid()) {
        // The pixels cannot be addressed, so nothing can be masked in place.
        if (ctx->framesBlacked++ == 0)
            ZM_LOG_ERROR("privacy_mask: stream %u frame of %zu bytes matches no announced or configured size "
                         "(%dx%d); %s", hdr->stream_id, payload, ctx->frameWidth, ctx->frameHeight,
                         ctx->blackOnMismatch ? "blacking out whole frames" : "passing frames UNMASKED");
        if (!ctx->blackOnMismatch) { forwardFrame(ctx, buf, size); return; }
        std::vector<uint8_t> black(static_cast<const uint8_t*>(buf), static_cast<const uint8_t*>(buf) + size);
        // Zero is black for RGB and gray; for YUV it is dark green, which hides the picture as well.
        std::memset(black.data() + sizeof(zm_frame_hdr_t), 0, payload);
        forwardFrame(ctx, black.data(), black.size());
        return;
    }
    const int w = fs.w, h = fs.h;
    if (!(ctx->fitted == fs)) {
        ctx->fitted = fs;
        ctx->fittedRegions.clear();
        for (const auto& poly : ctx->regions)
            ctx->fittedRegions.push_back(ctx->percent ? zm::privacy::percent_to_pixels(poly, fs) : poly);
    }

    std::vector<zm::privacy::Rect> rects;
    MaskMode mode = ctx->mode;
    // In a copy of a recording, `mode` is for what was found. Fixed regions are black.
    const MaskMode regionMode = ctx->plan ? MaskMode::Black : ctx->mode;
    if (ctx->plan) {
        const auto& cover = ctx->plan->at(hdr->pts_usec);
        if (cover.all) {
            mode = MaskMode::Black;
            rects = {{0, 0, w, h}};
        } else {
            for (const auto& b : cover.boxes) {
                const auto r = zm::privacy::expand_clamp(zm::privacy::fit_to_frame(b, w, h), 0, w, h);
                if (r.valid()) rects.push_back(r);
            }
        }
    }
    // Boxes for this frame, if dynamic masking is on.
    if (ctx->dyn) {
        ctx->framesSeen++;
        std::vector<zm::privacy::Box> boxes;
        {
            std::lock_guard<std::mutex> lock(ctx->dyn->mutex);
            boxes = ctx->dyn->store.lookup(static_cast<int>(hdr->stream_id), hdr->pts_usec);
        }
        for (const auto& b : boxes) {
            const auto r = zm::privacy::expand_clamp(zm::privacy::fit_to_frame(b, w, h), ctx->dyn->padding, w, h);
            if (r.valid()) rects.push_back(r);
        }
        if (!rects.empty()) { ctx->framesMasked++; ctx->boxesMasked += rects.size(); }
        if (ctx->framesSeen % kStatsEvery == 0) logStats(ctx, "periodic");
    }
    if (ctx->regions.empty() && rects.empty()) {
        forwardFrame(ctx, buf, size);   // nothing to mask on this frame; no copy
        return;
    }

    // Copy [hdr][payload] so we never mutate the caller's buffer.
    std::vector<uint8_t> copy(static_cast<const uint8_t*>(buf),
                              static_cast<const uint8_t*>(buf) + size);
    uint8_t* px = copy.data() + sizeof(zm_frame_hdr_t);

    if (layout == zm::privacy::Layout::Yuv420p) {
        // Luma at full size, then the two chroma planes at half size.
        const int cw = (w + 1) / 2, chh = (h + 1) / 2;
        std::vector<zm::privacy::Rect> halfRects;
        for (const auto& r : rects) halfRects.push_back({r.x0 / 2, r.y0 / 2, (r.x1 + 1) / 2, (r.y1 + 1) / 2});
        std::vector<std::vector<zm::privacy::Pt>> halfPolys;
        for (const auto& poly : ctx->fittedRegions) halfPolys.push_back(zm::privacy::halve(poly));
        const int halfBlur = std::max(1, ctx->blurSize / 2);
        maskPlane(mode, px, w, h, 1, rects, {}, ctx->blurSize, 0);
        maskPlane(regionMode, px, w, h, 1, {}, ctx->fittedRegions, ctx->blurSize, 0);
        uint8_t* u = px + static_cast<size_t>(w) * h;
        for (uint8_t* plane : {u, u + static_cast<size_t>(cw) * chh}) {
            maskPlane(mode, plane, cw, chh, 1, halfRects, {}, halfBlur, 128);
            maskPlane(regionMode, plane, cw, chh, 1, {}, halfPolys, halfBlur, 128);
        }
    } else {
        const int channels = layout == zm::privacy::Layout::Gray ? 1 : 3;
        maskPlane(mode, px, w, h, channels, rects, {}, ctx->blurSize, 0);
        maskPlane(regionMode, px, w, h, channels, {}, ctx->fittedRegions, ctx->blurSize, 0);
    }

    forwardFrame(ctx, copy.data(), copy.size());
}

}  // namespace

extern "C" ZM_PLUGIN_EXPORT void zm_plugin_init(zm_plugin_t* plugin) {
    if (!plugin) return;
    plugin->version = 1;
    plugin->type = ZM_PLUGIN_PROCESS;
    plugin->instance = nullptr;
    plugin->start = privacy_mask_start;
    plugin->stop = privacy_mask_stop;
    plugin->on_frame = privacy_mask_on_frame;
}
