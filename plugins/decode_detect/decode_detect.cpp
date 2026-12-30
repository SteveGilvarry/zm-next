// decode_detect — fused decode + detection in ONE synchronous stage. It dlopens an
// internal decode_ffmpeg and, for each decoded surface (delivered synchronously on
// the same thread), runs the HwBackend detect path (motion -> preprocess -> infer)
// and publishes "detection" events. Because decode and detect share one call, the
// surface never crosses a StageRunner queue, so the zero-copy path works in the
// real threaded pipeline. "hw" picks the backend. With zm-infer (infer_endpoint),
// "auto" decodes a small stream on the CPU: a GPU context would cost each camera
// hundreds of MB to save it a percent or so of one core.
//
// Config: model_path, model_format("auto"), input_size(640), conf_threshold(0.25), roi_motion(false),
//         motion{downsample, pixel_threshold, min_cells, luma_jump, multi_region, max_regions}
//         (gate tunables, see zm::hw::MotionParams; omitted = backend default),
//         zones([{name, type, points, units, min_pixel_threshold}], see zone_filter.hpp),
//         class_names([labels by class id], default COCO-80),
//         class_filter([ids]), stream_filter([ids]), hw("auto"),
//         decode_path("plugins/decode_ffmpeg/decode_ffmpeg.so"), codec(optional).

#include "zm_plugin.h"
#include "detect_run.hpp"
#include "grid_motion.hpp"
#include "hw_backend.hpp"
#include "zone_filter.hpp"
#include "gate_tuner.hpp"
#include "pace.hpp"
#include "confirm_objects.hpp"
#include "still_objects.hpp"
#include "stream_choice.hpp"
#include "zm/platform.hpp"
#include <nlohmann/json.hpp>

#include <dlfcn.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using json = nlohmann::json;

namespace {

static const char* kCoco[80] = {
    "person","bicycle","car","motorcycle","airplane","bus","train","truck","boat","traffic light",
    "fire hydrant","stop sign","parking meter","bench","bird","cat","dog","horse","sheep","cow",
    "elephant","bear","zebra","giraffe","backpack","umbrella","handbag","tie","suitcase","frisbee",
    "skis","snowboard","sports ball","kite","baseball bat","baseball glove","skateboard","surfboard",
    "tennis racket","bottle","wine glass","cup","fork","knife","spoon","bowl","banana","apple",
    "sandwich","orange","broccoli","carrot","hot dog","pizza","donut","cake","chair","couch",
    "potted plant","bed","dining table","toilet","tv","laptop","mouse","remote","keyboard","cell phone",
    "microwave","oven","toaster","sink","refrigerator","book","clock","vase","scissors","teddy bear",
    "hair drier","toothbrush"};

// The largest picture "auto" decodes on the CPU.
constexpr int64_t kCpuPixels = 1280 * 720;

// What the capture has said about its streams. "auto" waits for this to choose a
// backend. Leaked on stop, as an event may still be on its way in.
struct Announced {
    std::mutex mtx;
    bool running = true;
    zm::StreamChoice choice{zm::StreamChoice::Prefer::Smallest};   // as the inner decoder chooses
    struct Stream { std::string event; int64_t pixels = 0; };
    std::map<uint32_t, Stream> streams;
};

constexpr double kStillAfter = 30;   // seconds

struct Ctx {
    Announced* announced = nullptr; void* announcedSub = nullptr;   // set while "auto" waits
    std::string hw = "auto", decPath, codec, inferEndpoint;
    zm::hw::MotionParams motion;
    zm_host_api_t* host = nullptr; void* hostCtx = nullptr;
    void* decLib = nullptr; zm_plugin_t dec{}; bool decStarted = false;
    zm_host_api_t decHost{};
    std::unique_ptr<zm::hw::HwBackend> be;
    std::string model, modelFormat; int net = 640; float conf = 0.25f;
    bool roiMotion = false;
    bool motionEvents = false;   // publish a "motion" event for each frame the gate fires on
    int gpuId = 0;
    std::vector<int> classes, streamFilter;
    std::vector<std::string> classNames;   // labels by class id; empty = COCO-80
    zm::zones::ZoneSet zones;   // empty = the whole frame counts
    // Gate accounting, logged every kStatsEvery frames and on stop: how many
    // decoded surfaces arrived, how many the motion gate dropped, how many
    // regions ran through preprocess+infer, and how many detections came out.
    // zoneGated counts frames whose motion was all outside the zones, zoneDets
    // the detections dropped for the same reason.
    uint64_t framesIn = 0, framesGated = 0, infers = 0, dets = 0, zoneGated = 0, zoneDets = 0;
    // Self-tuning (gate_tuner.hpp). baseCells is the gate's min_cells before the
    // tuner's scale: the configured value, or the backend default once the
    // frame size is known.
    zm::gate::Tuner tuner;
    zm::gate::Pace pace;   // max_fps
    zm::gate::StillObjects still{kStillAfter};   // parked cars and the like
    zm::gate::ConfirmObjects confirm;            // what has been seen too few times to count
    bool lookedOnce = false;
    int width = 0, height = 0;   // of the picture before; all of the above is in its pixels
    zm::hw::FaultPolicy faults;
    int cfgCells = 0, cfgDownsample = 0, baseCells = 0;
    bool scaled = false;   // the gate has its min_cells from the tuner
    int maxRegions = 8;          // looks for one frame
    FILE* gateDump = nullptr;   // ZM_GATE_DUMP: per-frame gate histogram and detections, for tuning work
};
constexpr uint64_t kStatsEvery = 250;

// The label for a class id: the configured names when there are any, COCO-80
// otherwise, and "object" for an id past the end of the list.
const char* className(const Ctx* c, int id) {
    if (!c->classNames.empty())
        return (id >= 0 && id < static_cast<int>(c->classNames.size())) ? c->classNames[id].c_str() : "object";
    return (id >= 0 && id < 80) ? kCoco[id] : "object";
}

void logStats(Ctx* c, const char* when) {
    ZM_LOG_INFO("decode_detect stats (%s): frames=%llu gated=%llu infers=%llu detections=%llu "
                "zone_gated=%llu zone_dropped=%llu held=%llu probes=%llu gate_scale=%.2f",
                when, (unsigned long long)c->framesIn, (unsigned long long)c->framesGated,
                (unsigned long long)c->infers, (unsigned long long)c->dets,
                (unsigned long long)c->zoneGated, (unsigned long long)c->zoneDets,
                c->tuner.held(), c->tuner.probes(), c->tuner.scale());
}

bool streamAllowed(Ctx* c, uint32_t sid) {
    if (c->streamFilter.empty()) return true;
    for (int v : c->streamFilter) if (static_cast<uint32_t>(v) == sid) return true;
    return false;
}

std::vector<zm::gate::Box> tunerBoxes(const std::vector<zm::hw::Detection>& dets) {
    std::vector<zm::gate::Box> out;
    out.reserve(dets.size());
    for (const auto& d : dets) out.push_back({d.class_id, d.confidence, d.x, d.y, d.w, d.h});
    return out;
}

// Boxes and regions are in the decoded surface's pixels (`w`x`h`), published as
// frame_w/frame_h so a consumer can scale them onto another stream. Call it for the
// looks that found nothing too. `parts`: where it looked; none = everywhere.
void publish(Ctx* c, const zm_frame_hdr_t* hdr, const std::vector<zm::hw::Detection>& dets, int w, int h,
             const std::vector<zm::gate::Box>& parts) {
    std::vector<std::string> labels;
    for (const auto& d : dets) labels.push_back(className(c, d.class_id));
    const double now = static_cast<double>(hdr->pts_usec) / 1e6;
    const auto boxes = tunerBoxes(dets);
    const auto still = dets.empty() ? std::vector<bool>() : c->still.seen(now, boxes, labels);
    const auto tentative = c->confirm.tentative(now, boxes, labels, static_cast<float>(std::max(w, h)) / static_cast<float>(c->net), still, parts, static_cast<float>(std::min(w, h)));
    if (dets.empty() || !c->host || !c->host->publish_evt) return;
    json arr = json::array();
    for (size_t i = 0; i < dets.size(); ++i) {
        const auto& d = dets[i];
        json o = {{"label", labels[i]}, {"confidence", d.confidence},
                  {"bbox", {d.x, d.y, d.w, d.h}}, {"class_id", d.class_id}};
        if (still[i]) o["still"] = true;
        if (tentative[i]) o["tentative"] = true;
        if (!c->zones.empty()) o["zones"] = c->zones.names({d.x, d.y, d.w, d.h});
        arr.push_back(std::move(o));
    }
    json ev;
    ev["type"] = "detection"; ev["stream_id"] = hdr->stream_id; ev["pts_usec"] = hdr->pts_usec;
    ev["frame_w"] = w; ev["frame_h"] = h;
    ev["detections"] = std::move(arr);
    c->host->publish_evt(c->hostCtx, ev.dump().c_str());
}

// The gate fired on this frame: say where, so motion alone can raise the alarm
// and start a recording, as a ZoneMinder Modect monitor does.
void publishMotion(Ctx* c, const zm_frame_hdr_t* hdr, const std::vector<zm::hw::Region>& regions, int w, int h) {
    if (!c->host || !c->host->publish_evt) return;
    json boxes = json::array();
    std::vector<std::string> zoneNames;
    for (const auto& r : regions) {
        boxes.push_back({r.x, r.y, r.w, r.h});
        if (!c->zones.empty())
            for (auto& n : c->zones.names({static_cast<float>(r.x), static_cast<float>(r.y),
                                           static_cast<float>(r.w), static_cast<float>(r.h)}))
                if (std::find(zoneNames.begin(), zoneNames.end(), n) == zoneNames.end()) zoneNames.push_back(std::move(n));
    }
    json ev = {{"type", "motion"}, {"stream_id", hdr->stream_id}, {"pts_usec", hdr->pts_usec},
               {"regions", std::move(boxes)}, {"frame_w", w}, {"frame_h", h}};
    if (!c->zones.empty()) ev["zones"] = zoneNames;
    c->host->publish_evt(c->hostCtx, ev.dump().c_str());
}

// One JSON line per frame: pts, the gate's |diff| histogram and every detection
// as [class, confidence, x, y, w, h].
void dumpGate(Ctx* c, const zm_frame_hdr_t* hdr, const std::vector<zm::hw::Detection>& dets) {
    zm::hw::MotionStats st;
    if (!c->be->motion_stats(st)) return;
    json d = json::array();
    for (const auto& b : dets)
        d.push_back({b.class_id, std::lround(b.confidence * 100), std::lround(b.x), std::lround(b.y),
                     std::lround(b.w), std::lround(b.h)});
    json line = {{"pts", hdr->pts_usec}, {"cells", st.cells}, {"changed", st.changed},
                 {"hist", std::vector<unsigned int>(st.hist, st.hist + zm::hw::MotionStats::kBins)},
                 {"dets", std::move(d)}};
    std::fprintf(c->gateDump, "%s\n", line.dump().c_str());
}

// The tuner changed its scale: give the gate its new changed-cell count.
void applyGateScale(Ctx* c, double scale) {
    zm::hw::MotionParams p;
    p.min_cells = std::max(1, static_cast<int>(std::lround(c->baseCells * scale)));
    c->be->set_motion_params(p);
    c->scaled = true;
    ZM_LOG_INFO("decode_detect: gate self-tune: min_cells %d (x%.2f)", p.min_cells, scale);
}

void publishDegraded(Ctx* c, bool degraded, const std::string& reason) {
    if (!c->host || !c->host->publish_evt) return;
    const json ev = {{"type", "worker_degraded"}, {"component", "decode_detect"}, {"effect", "detections_dropped"},
                     {"degraded", degraded}, {"reason", reason}};
    c->host->publish_evt(c->hostCtx, ev.dump(-1, ' ', false, json::error_handler_t::replace).c_str());
}

// Detection failed on a frame. The recording goes on either way.
void onFault(Ctx* c, const std::string& why) {
    const auto action = c->faults.failed();
    if (action == zm::hw::FaultPolicy::Action::None) return;
    ZM_LOG_ERROR("decode_detect: detection keeps failing: %s", why.c_str());
    if (action == zm::hw::FaultPolicy::Action::Report) {
        publishDegraded(c, true, why);
        return;
    }
    // It worked before, so the GPU is lost to this process. Exit code 70 has
    // zm-api start a fresh one.
    std::fprintf(stderr, "[decode_detect] the GPU stopped working (%s); exiting for a restart\n", why.c_str());
    std::_Exit(70);
}

// The camera changed the size of its picture, so nothing is where it was.
void startOver(Ctx* c, int width, int height) {
    if (c->width) ZM_LOG_INFO("decode_detect: the picture is %dx%d now, it was %dx%d", width, height, c->width, c->height);
    c->width = width;
    c->height = height;
    c->tuner.start_over();
    c->still.start_over();
    c->confirm.start_over();
    c->lookedOnce = false;
    c->baseCells = 0;
}

// Called by the internal decoder for each decoded surface — SYNCHRONOUS, same
// thread as on_frame(), so the GPU surface is valid for the whole detect.
void detectFrame(Ctx* c, const void* buf, size_t size) {
    const auto* hdr = static_cast<const zm_frame_hdr_t*>(buf);
    // Accept any surface descriptor (CUDA, VideoToolbox, or the CPU backend's
    // software picture); the backend's acquire() interprets it for its platform.
    if (!c->be || (hdr->hw_type != ZM_HW_CUDA && hdr->hw_type != ZM_HW_VTB && hdr->hw_type != ZM_HW_CPU) ||
        size < sizeof(zm_frame_hdr_t) + sizeof(zm_gpu_frame_t)) return;
    if (!c->pace.due(static_cast<double>(hdr->pts_usec) / 1e6)) return;
    const auto* g = reinterpret_cast<const zm_gpu_frame_t*>(static_cast<const uint8_t*>(buf) + sizeof(zm_frame_hdr_t));
    auto& be = *c->be;
    zm::hw::HeldSurface held(be, g->av_frame);
    if (!held) return;
    const zm::hw::Surface& s = held.get();
    const int sw = s.width, sh = s.height;  // the surface is released before publish
    std::vector<zm::hw::Detection> dets, more;   // `more`: found while looking again for something
    std::vector<zm::gate::Box> parts;            // of the picture that were looked at; none = all of it
    c->framesIn++;
    zm_frame_analysed(c->host, c->hostCtx);
    const bool zoned = !c->zones.empty();
    if (zoned) c->zones.resolve(s.width, s.height);
    const double now = static_cast<double>(hdr->pts_usec) / 1e6;
    bool fired = false, probed = false;
    if (sw != c->width || sh != c->height) startOver(c, sw, sh);
    if (c->roiMotion) {
        if (c->baseCells == 0) {
            const bool movers = c->motion.regions > 0;
            const int ds = c->cfgDownsample > 0 ? c->cfgDownsample : zm::hw::default_cell(s.height, movers);
            const int cells = (s.width / ds) * (s.height / ds);
            c->baseCells = c->cfgCells > 0 ? c->cfgCells
                         : movers ? zm::motion::default_mover_cells(cells) : zm::motion::default_gate_cells(cells);
            if (c->scaled) applyGateScale(c, c->tuner.scale());
        }
        auto regions = be.motion(s);
        if (!c->tuner.accept(!regions.empty())) regions.clear();
        if (regions.empty()) c->framesGated++;
        else if (zoned) {
            regions = c->zones.filter_motion(regions);
            if (regions.empty()) c->zoneGated++;
        }
        if (c->motionEvents && !regions.empty()) publishMotion(c, hdr, regions, sw, sh);
        fired = !regions.empty();
        const auto look = [&](int x, int y, int rw, int rh, std::vector<zm::hw::Detection>& into) {
            const auto d = zm::hw::detect(be, s, {x, y, rw, rh}, c->conf, c->classes);
            c->infers++;
            into.insert(into.end(), d.begin(), d.end());
            parts.push_back({-1, 0, static_cast<float>(x), static_cast<float>(y), static_cast<float>(rw), static_cast<float>(rh)});
        };
        if (fired && !be.crops()) regions = {{0, 0, 0, 0}};
        else regions = zm::hw::look_regions(regions, c->net, sw, sh, c->maxRegions);
        for (const auto& r : regions) look(r.x, r.y, r.w, r.h, dets);
        // The gate doesn't fire for somebody who stands there already.
        if (!fired && !c->lookedOnce && c->confirm.on()) look(0, 0, 0, 0, more);
        for (const auto& p : c->confirm.look_again(parts))
            look(static_cast<int>(p.x), static_cast<int>(p.y), static_cast<int>(p.w), static_cast<int>(p.h), more);
        probed = parts.empty() && c->tuner.probe_due(now);
        // The gate is quiet: look at the whole frame for what it may have missed.
        if (probed) look(0, 0, 0, 0, dets);
        c->lookedOnce = c->lookedOnce || !parts.empty();
    } else {
        if (c->gateDump) be.motion(s);   // statistics only; every frame is still inferred
        dets = zm::hw::detect(be, s, {}, c->conf, c->classes);
        c->infers++;
    }
    held.release();
    const bool looked = !parts.empty() || !c->roiMotion;
    if (looked && c->faults.worked()) publishDegraded(c, false, "detection works again");
    if (c->gateDump) dumpGate(c, hdr, dets);
    if (zoned) {
        // A region or a full frame can hold objects outside the zones.
        for (auto* found : {&dets, &more}) {
            const size_t before = found->size();
            found->erase(std::remove_if(found->begin(), found->end(), [c](const zm::hw::Detection& d) {
                             return !c->zones.counts({d.x, d.y, d.w, d.h});
                         }), found->end());
            c->zoneDets += before - found->size();
        }
    }
    if (fired) {
        if (auto scale = c->tuner.fired(now, tunerBoxes(dets))) applyGateScale(c, *scale);
    } else if (probed) {
        const auto r = c->tuner.probe(now, tunerBoxes(dets));
        if (r.scale) applyGateScale(c, *r.scale);
        if (!r.moved) dets.clear();   // fixtures only: nothing to report
    }
    if (!more.empty()) {   // two parts of the picture can hold the same object
        dets.insert(dets.end(), more.begin(), more.end());
        dets = zm::detect::merge_overlapping(dets, 0.5f);
    }
    c->dets += dets.size();
    if (c->framesIn % kStatsEvery == 0) logStats(c, "periodic");
    if (looked) publish(c, hdr, dets, sw, sh, parts);
}

void on_decoded(void* vc, const void* buf, size_t size) {
    Ctx* c = static_cast<Ctx*>(vc);
    try {
        detectFrame(c, buf, size);
    } catch (const std::exception& e) {
        onFault(c, e.what());
    }
}

// Host-API forwarders for the internal decode instance (host_ctx = Ctx*): pass
// log / event sub-pub through to the real host so the decoder still learns codec
// from StreamMetadata; route its output frames to on_decoded().
void fwd_log(void* hc, zm_log_level_t lvl, const char* m) { Ctx* c = (Ctx*)hc; if (c->host && c->host->log) c->host->log(c->hostCtx, lvl, m); }
void* fwd_sub(void* hc, void (*cb)(void*, const char*), void* u) {
    Ctx* c = (Ctx*)hc;
    void* sub = (c->host && c->host->subscribe_evt) ? c->host->subscribe_evt(c->hostCtx, cb, u) : nullptr;
    if (c->announced) {
        // The capture spoke before this decoder existed: repeat it.
        std::vector<std::string> heard;
        {
            std::lock_guard<std::mutex> lk(c->announced->mtx);
            for (const auto& [id, st] : c->announced->streams) heard.push_back(st.event);
        }
        for (const auto& ev : heard) cb(u, ev.c_str());
    }
    return sub;
}
void fwd_unsub(void* hc, void* h) { Ctx* c = (Ctx*)hc; if (c->host && c->host->unsubscribe_evt) c->host->unsubscribe_evt(c->hostCtx, h); }
void fwd_pub(void* hc, const char* j) { Ctx* c = (Ctx*)hc; if (c->host && c->host->publish_evt) c->host->publish_evt(c->hostCtx, j); }

int64_t nowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void dropAnnounced(Ctx* c) {
    if (!c->announced) return;
    if (c->announcedSub && c->host->unsubscribe_evt) c->host->unsubscribe_evt(c->hostCtx, c->announcedSub);
    std::lock_guard<std::mutex> lk(c->announced->mtx);
    c->announced->running = false;
    c->announced->streams.clear();
    c->announced = nullptr;
}

// Make the backend and the decoder that feeds it.
void openBackend(Ctx* c, const std::string& hw) {
    // Resolve "auto" to the platform's preferred backend, trying in order until one
    // is both compiled in and available (make_backend returns null otherwise).
    std::vector<std::string> order;
    if (hw == "auto") {
#if defined(__APPLE__)
        order = {"metal"};
#else
        order = {"cuda", "vaapi", "vulkan", "openvino"};
#endif
    } else {
        order = {hw};
    }
    std::string chosen;
    for (const auto& k : order) { c->be = zm::hw::make_backend(k); if (c->be) { chosen = k; break; } }
    if (!c->be) { ZM_LOG_ERROR("decode_detect: no backend for hw='%s' (pass-through)", hw.c_str()); publishDegraded(c, true, "no GPU backend for hw=" + hw); return; }
    if (!c->inferEndpoint.empty()) {
        if (c->be->set_option("infer_endpoint", c->inferEndpoint)) {
            c->be->set_event_sink([c](const std::string& ev) {
                if (c->host && c->host->publish_evt) c->host->publish_evt(c->hostCtx, ev.c_str());
            });
            ZM_LOG_INFO("decode_detect: inference via zm-infer at %s (gpu %d); no local session",
                        c->inferEndpoint.c_str(), c->gpuId);
        } else {
            ZM_LOG_WARN("decode_detect: the %s backend has no remote inference; using a local session", chosen.c_str());
        }
    }
    if (!c->be->load_model({c->model, c->net, c->modelFormat})) {
        const std::string why = c->be->load_error().empty() ? c->model : c->model + ": " + c->be->load_error();
        ZM_LOG_ERROR("decode_detect: the model did not load: %s", why.c_str());
        publishDegraded(c, true, "the model did not load: " + why);
    }
    c->be->set_motion_params(c->motion);
    if (const char* dump = std::getenv("ZM_GATE_DUMP"); dump && *dump) {
        c->gateDump = std::fopen(dump, "w");
        if (!c->gateDump) ZM_LOG_WARN("decode_detect: cannot write ZM_GATE_DUMP file %s", dump);
    }

    // The inner decode's hwaccel must produce the surface kind the backend expects.
    auto hwaccelFor = [](const std::string& b) -> std::string {
        if (b == "metal")  return "videotoolbox";
        if (b == "cuda")   return "cuda";
        if (b == "vaapi" || b == "vulkan") return "vaapi";
        return "none";
    };
    const std::string decHwaccel = hwaccelFor(chosen);

    c->decLib = dlopen(c->decPath.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!c->decLib) { ZM_LOG_ERROR("decode_detect: dlopen %s: %s", c->decPath.c_str(), dlerror()); return; }
    auto init = (void(*)(zm_plugin_t*))dlsym(c->decLib, "zm_plugin_init");
    if (!init) { ZM_LOG_ERROR("decode_detect: zm_plugin_init missing in decode"); return; }
    init(&c->dec);
    // The host checks the ABI of what it loads; this one it never sees.
    if (c->dec.version != ZM_PLUGIN_ABI_VERSION) {
        ZM_LOG_ERROR("decode_detect: %s was built for plugin ABI %u, this zm-next has %u", c->decPath.c_str(),
                     c->dec.version, ZM_PLUGIN_ABI_VERSION);
        c->dec = {};
        return;
    }
    c->decHost.log = fwd_log; c->decHost.on_frame = on_decoded; c->decHost.publish_evt = fwd_pub;
    c->decHost.subscribe_evt = fwd_sub; c->decHost.unsubscribe_evt = fwd_unsub;
    // gpu_output: on_decoded consumes each surface inside the decoder's on_frame
    // call, which is the one case where passing the GPU descriptor is safe.
    json dcfg; dcfg["hwaccel"] = decHwaccel; dcfg["output_format"] = "yuv420p"; dcfg["scale"] = "orig";
    dcfg["gpu_output"] = true;
    if (chosen == "cpu") dcfg["threads"] = 1;   // a small stream; more threads only cost memory and delay
    if (!c->codec.empty()) dcfg["codec"] = c->codec;
    if (!c->streamFilter.empty()) dcfg["stream_filter"] = {c->streamFilter.front()};
    if (c->dec.start(&c->dec, &c->decHost, c, dcfg.dump().c_str()) == 0) c->decStarted = true;
    else {
        ZM_LOG_ERROR("decode_detect: internal decode start failed");
        publishDegraded(c, true, "the decoder did not start");
    }

    ZM_LOG_INFO("decode_detect: fused decode+detect via %s backend (hwaccel=%s, roi_motion=%d, "
                "motion{ds=%d thr=%d min_cells=%d luma_jump=%d; 0 = default} multi_region=%d max_regions=%d "
                "persist_frames=%d self_tune=%d)",
                chosen.c_str(), decHwaccel.c_str(), static_cast<int>(c->roiMotion),
                c->motion.downsample, c->motion.pixel_threshold, c->motion.min_cells, c->motion.luma_jump, c->motion.regions, c->maxRegions,
                c->tuner.config().persist_frames, static_cast<int>(c->tuner.config().teach));
}

// The capture described a video stream.
void onAnnounced(void* user, const char* text) {
    auto* a = static_cast<Announced*>(user);
    if (!text) return;
    const auto j = json::parse(text, nullptr, false);
    if (!j.is_object() || j.value("event", json()) != "StreamMetadata" || j.value("media", json("video")) != "video" ||
        !j.contains("stream_id") || !j["stream_id"].is_number_unsigned()) return;
    const auto number = [&j](const char* key) { const auto it = j.find(key); return it != j.end() && it->is_number_integer() ? it->get<int>() : 0; };
    const int w = number("width"), h = number("height");
    std::lock_guard<std::mutex> lk(a->mtx);
    if (!a->running) return;
    const auto id = j["stream_id"].get<uint32_t>();
    a->streams[id] = {text, static_cast<int64_t>(w) * h};
    a->choice.announced(id, w, h, number("streams"), nowUs());
}

// "auto" with zm-infer: open the backend once it is known which stream this node
// will use. False while it is not.
bool openForStream(Ctx* c, uint32_t frameStream) {
    int64_t pixels = 0;
    {
        std::lock_guard<std::mutex> lk(c->announced->mtx);
        const int64_t want = c->announced->choice.for_frame(frameStream, nowUs());
        if (want < 0) return false;
        const auto it = c->announced->streams.find(static_cast<uint32_t>(want));
        if (it != c->announced->streams.end()) pixels = it->second.pixels;
    }
    openBackend(c, pixels > 0 && pixels <= kCpuPixels ? "cpu" : "auto");
    dropAnnounced(c);
    return true;
}

int start(zm_plugin_t* plugin, zm_host_api_t* host, void* host_ctx, const char* json_cfg) {
    auto* c = new Ctx(); c->host = host; c->hostCtx = host_ctx;
    zm_plugin_set_log_context(host, host_ctx);
    zm::hw::MotionParams& mp = c->motion;
    // Beside the executable, like every other plugin, so the worker's working
    // directory does not matter.
    mp.regions = 1;
    c->decPath = zm::plugins_dir() + "/decode_ffmpeg/decode_ffmpeg" ZM_PLUGIN_EXT;
    try {
        auto j = json::parse(json_cfg ? json_cfg : "{}");
        c->model = j.value("model_path", std::string());
        c->modelFormat = j.value("model_format", std::string());
        c->net = j.value("input_size", 640);
        c->conf = j.value("conf_threshold", 0.25f);
        c->roiMotion = j.value("roi_motion", false);
        c->motionEvents = j.value("motion_events", false);
        c->pace = zm::gate::Pace(j.value("max_fps", 5.0));
        c->still = zm::gate::StillObjects(j.value("still_after", kStillAfter), c->pace.period());
        c->confirm = zm::gate::ConfirmObjects(j.value("confirm_looks", 1), c->pace.period());
        if (j.contains("motion") && j["motion"].is_object()) {
            const auto& m = j["motion"];
            mp.downsample      = m.value("downsample", 0);
            mp.pixel_threshold = m.value("pixel_threshold", 0);
            mp.min_cells       = m.value("min_cells", 0);
            mp.luma_jump       = m.value("luma_jump", 0);
            // Somebody who chose min_cells alone chose it for the one box.
            mp.regions         = m.value("multi_region", mp.min_cells == 0) ? 1 : 0;
            if (const int n = m.value("max_regions", 0); n > 0) c->maxRegions = n;
            zm::gate::Config tc;
            tc.teach = m.value("self_tune", false);
            tc.persist_frames = std::max(1, m.value("persist_frames", tc.teach ? 3 : 1));
            tc.probe_interval_s = std::max(0.5, m.value("probe_interval", tc.probe_interval_s));
            c->tuner = zm::gate::Tuner(tc);
            c->cfgCells = mp.min_cells;
            c->cfgDownsample = mp.downsample;
        }
        if (j.contains("zones")) {
            std::vector<std::string> skipped;
            const size_t n = c->zones.load(j["zones"], &skipped);
            for (const auto& s : skipped) ZM_LOG_WARN("decode_detect: zone skipped: %s", s.c_str());
            // ZoneMinder's MinPixelThreshold stands in for the gate threshold
            // unless the pipeline sets motion.pixel_threshold itself.
            if (mp.pixel_threshold == 0) mp.pixel_threshold = c->zones.min_pixel_threshold();
            ZM_LOG_INFO("decode_detect: %zu zone(s) loaded", n);
        }
        if (j.contains("class_names") && j["class_names"].is_array())
            for (const auto& n : j["class_names"]) c->classNames.push_back(n.is_string() ? n.get<std::string>() : "object");
        if (j.contains("class_filter") && j["class_filter"].is_array()) c->classes = j["class_filter"].get<std::vector<int>>();
        if (j.contains("stream_filter") && j["stream_filter"].is_array()) c->streamFilter = j["stream_filter"].get<std::vector<int>>();
        c->hw = j.value("hw", c->hw); c->decPath = j.value("decode_path", c->decPath); c->codec = j.value("codec", std::string());
        // Shared inference (zm-api injects these): run detection in the per-GPU
        // zm-infer daemon at this socket. gpu_id names that daemon's GPU; this
        // worker's own GPU is whichever the process sees (CUDA_VISIBLE_DEVICES).
        c->inferEndpoint = j.value("infer_endpoint", std::string());
        c->gpuId = j.value("gpu_id", 0);
    } catch (const std::exception& e) { ZM_LOG_ERROR("decode_detect: config parse failed: %s", e.what()); }

    plugin->instance = c;
    if (c->hw == "auto" && !c->inferEndpoint.empty() && host && host->subscribe_evt) {
        // The backend depends on the stream's size: chosen at the first frame.
        c->announced = new Announced();
        if (!c->streamFilter.empty()) c->announced->choice.set(static_cast<uint32_t>(c->streamFilter.front()));
        c->announcedSub = host->subscribe_evt(host_ctx, onAnnounced, c->announced);
        return 0;
    }
    openBackend(c, c->hw);
    return 0;
}

void stop(zm_plugin_t* plugin) {
    if (!plugin || !plugin->instance) return;
    auto* c = static_cast<Ctx*>(plugin->instance);
    dropAnnounced(c);
    if (c->framesIn) logStats(c, "final");
    if (c->gateDump) std::fclose(c->gateDump);
    if (c->decStarted && c->dec.stop) c->dec.stop(&c->dec);
    if (c->decLib) dlclose(c->decLib);
    delete c; plugin->instance = nullptr;
}

void on_frame(zm_plugin_t* plugin, const void* buf, size_t size) {
    auto* c = plugin ? static_cast<Ctx*>(plugin->instance) : nullptr;
    if (!c) return;
    if (c->host && c->host->on_frame) c->host->on_frame(c->hostCtx, buf, size);  // pass-through
    if (size < sizeof(zm_frame_hdr_t)) return;
    const auto* hdr = static_cast<const zm_frame_hdr_t*>(buf);
    if (hdr->hw_type != ZM_FRAME_COMPRESSED || !streamAllowed(c, hdr->stream_id)) return;
    if (c->announced && !openForStream(c, hdr->stream_id)) return;
    if (c->decStarted) c->dec.on_frame(&c->dec, buf, size);   // -> on_decoded() synchronously
}

}  // namespace

extern "C" ZM_PLUGIN_EXPORT void zm_plugin_init(zm_plugin_t* plugin) {
    if (!plugin) return;
    plugin->version = 1; plugin->type = ZM_PLUGIN_PROCESS; plugin->instance = nullptr;
    plugin->start = start; plugin->stop = stop; plugin->on_frame = on_frame;
}
