// vehicle_speed: measures how fast tracked vehicles pass a fixed camera.
//
// Consumes "tracked_detection" events (from the tracker plugin) and publishes one
// event per vehicle per pass, once the vehicle has left the measuring zone:
//   {"type":"vehicle_speed","stream_id":N,"track_id":K,"label":"car","pts_usec":T,
//    "kmh":47.3,"margin_kmh":1.6,"direction":"forward"|"reverse",
//    "length_m":4.5,"distance_m":18.2,"frames":36,
//    "limit_kmh":50,"over_limit":false}          (the last two only with limit_kmh set)
// "forward" is towards increasing road x of the calibration points.
//
// The road calibration and the measurement itself are in speed_core.hpp. Passes
// that cannot be measured well are counted and dropped, never guessed.
//
// Frames pass through untouched. They matter only as a clock: a detector sends no
// event for an empty road, so frame times are what tell us a vehicle has gone.
//
// Lifetime follows plugins/analytics_rules: the state handed to subscribe_evt is
// leaked on stop, so a callback already in flight never touches freed memory.

#include "speed_core.hpp"

#include <zm_plugin.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using json = nlohmann::json;
using namespace zm::speed;

namespace {

struct State {
    zm_host_api_t* host = nullptr;
    void* host_ctx = nullptr;
    void* sub = nullptr;
    std::atomic<bool> running{false};

    // Set once in start(), read-only after. No calibration means nothing is measured.
    std::optional<Calibration> calibration;
    std::vector<PointPair> points;
    Settings settings;
    std::set<std::string> classes{"car", "truck", "bus", "motorcycle"};
    std::optional<int> stream_id;
    std::optional<double> limit_kmh;

    std::mutex mutex;
    std::map<int, Meter> meters;   // by stream
};

struct Ctx {
    zm_host_api_t* host = nullptr;
    void* host_ctx = nullptr;
    State* state = nullptr;   // leaked on stop
};

Pt point(const json& a) {
    if (!a.is_array() || a.size() != 2) throw std::runtime_error("a point must be [x, y]");
    return {a[0].get<double>(), a[1].get<double>()};
}

double positive(double value, const char* key) {
    if (!(value > 0)) throw std::runtime_error(std::string(key) + " must be above 0");
    return value;
}

// Throws on anything unusable: a half-understood calibration gives wrong speeds.
void configure(State& s, const json& cfg) {
    if (!cfg.contains("calibration")) throw std::runtime_error("no calibration");
    const json& c = cfg.at("calibration");
    CalibrationInput in;
    const Pt frame = point(c.at("frame"));
    in.frame_w = frame.x; in.frame_h = frame.y;
    const double factor = cfg.value("speed_factor", 1.0);
    if (!(factor >= 0.5 && factor <= 2)) throw std::runtime_error("speed_factor must be between 0.5 and 2; redo the calibration instead");
    for (const auto& p : c.at("points")) {
        const Pt road = point(p.at("road"));
        in.points.push_back({point(p.at("image")), {road.x * factor, road.y * factor}});
    }
    if (c.contains("straight_lines"))
        for (const auto& line : c.at("straight_lines")) {
            std::vector<Pt> l;
            for (const auto& p : line) l.push_back(point(p));
            in.straight_lines.push_back(std::move(l));
        }

    if (cfg.contains("zone")) {
        for (const auto& p : cfg.at("zone")) s.settings.zone.push_back(point(p));
        if (!s.settings.zone.empty() && s.settings.zone.size() < 3) throw std::runtime_error("zone needs at least 3 points");
    }
    if (cfg.contains("classes")) s.classes = cfg.at("classes").get<std::set<std::string>>();
    if (cfg.contains("stream_id")) s.stream_id = cfg.at("stream_id").get<int>();
    if (cfg.contains("limit_kmh")) s.limit_kmh = positive(cfg.at("limit_kmh").get<double>(), "limit_kmh");
    s.settings.min_frames = static_cast<int>(positive(cfg.value("min_frames", s.settings.min_frames), "min_frames"));
    s.settings.min_distance_m = positive(cfg.value("min_distance_m", s.settings.min_distance_m), "min_distance_m");
    s.settings.max_margin_pct = positive(cfg.value("max_margin_pct", s.settings.max_margin_pct), "max_margin_pct");
    s.settings.calibration_error_pct = positive(cfg.value("calibration_error_pct", s.settings.calibration_error_pct), "calibration_error_pct");

    std::string error;
    auto cal = Calibration::solve(in, error);
    if (!cal) throw std::runtime_error(error);
    if (in.points.size() == 4)
        ZM_LOG_WARN("vehicle_speed: only 4 road points, so a mistyped one cannot be noticed; add a fifth to check them");
    ZM_LOG_INFO("vehicle_speed: calibrated from %zu points, fitting them to %.1f px", in.points.size(), cal->error_px);
    s.points = in.points;
    s.calibration = std::move(cal);
}

double tenths(double v) { return std::round(v * 10) / 10; }

// Publishing runs the other plugins' handlers, so do it without holding the mutex.
void publish(State& s, int stream, const std::vector<Reading>& readings) {
    for (const auto& r : readings) {
        json e{{"type", "vehicle_speed"}, {"stream_id", stream}, {"track_id", r.track_id}, {"label", r.label},
               {"pts_usec", r.pts_usec}, {"kmh", tenths(r.kmh)}, {"margin_kmh", tenths(r.margin_kmh)},
               {"direction", r.forward ? "forward" : "reverse"}, {"length_m", tenths(r.length_m)},
               {"distance_m", tenths(r.distance_m)}, {"frames", r.frames}};
        if (s.limit_kmh) {
            e["limit_kmh"] = *s.limit_kmh;
            e["over_limit"] = r.kmh - r.margin_kmh > *s.limit_kmh;   // over even if the reading is high
        }
        if (s.host && s.host->publish_evt) s.host->publish_evt(s.host_ctx, e.dump().c_str());
    }
}

void handle_event(State& s, const char* msg) {
    if (!s.running.load()) return;
    const json j = json::parse(msg ? msg : "", nullptr, false);
    if (!j.is_object()) return;
    int stream = 0;
    std::vector<Reading> out;
    try {
        if (j.value("type", std::string()) != "tracked_detection" || !j.contains("detections")) return;
        stream = j.value("stream_id", 0);
        if (s.stream_id && *s.stream_id != stream) return;
        const auto pts = j.value("pts_usec", uint64_t{0});
        const double w = j.value("frame_w", 0.0), h = j.value("frame_h", 0.0);
        std::lock_guard<std::mutex> lock(s.mutex);
        Meter& meter = s.meters.try_emplace(stream, *s.calibration, s.points, s.settings).first->second;
        for (const auto& d : j.at("detections")) {
            if (!d.is_object() || !d.contains("bbox")) continue;
            try {
                const int id = d.value("track_id", 0);
                const auto label = d.value("label", std::string());
                const json& b = d.at("bbox");
                if (id == 0 || !s.classes.count(label) || b.size() < 4) continue;
                meter.add(id, label, pts, {b[0].get<double>(), b[1].get<double>(), b[2].get<double>(), b[3].get<double>()}, w, h);
            } catch (const json::exception&) {}   // skip that detection only
        }
        out = meter.finish(pts);
    } catch (const json::exception&) {
        return;
    }
    publish(s, stream, out);
}

int start(zm_plugin_t* plugin, zm_host_api_t* host, void* host_ctx, const char* json_cfg) {
    zm_plugin_set_log_context(host, host_ctx);
    auto* s = new State();   // leaked on stop
    s->host = host;
    s->host_ctx = host_ctx;
    plugin->instance = new Ctx{host, host_ctx, s};
    try {
        configure(*s, json::parse(json_cfg ? json_cfg : "{}"));
    } catch (const std::exception& e) {
        // The rest of the pipeline (recording, alerts) should not go down with this.
        ZM_LOG_ERROR("vehicle_speed: no speeds will be measured: %s", e.what());
        s->calibration.reset();
        return 0;
    }
    s->running.store(true);
    if (host && host->subscribe_evt)
        s->sub = host->subscribe_evt(host_ctx, [](void* user, const char* e) { handle_event(*static_cast<State*>(user), e); }, s);
    return 0;
}

void stop(zm_plugin_t* plugin) {
    if (!plugin || !plugin->instance) return;
    auto* ctx = static_cast<Ctx*>(plugin->instance);
    State& s = *ctx->state;
    if (s.running.load()) {
        if (ctx->host && ctx->host->unsubscribe_evt) ctx->host->unsubscribe_evt(ctx->host_ctx, s.sub);
        s.running.store(false);
        std::vector<std::pair<int, std::vector<Reading>>> last;
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            for (auto& [stream, m] : s.meters) {
                last.emplace_back(stream, m.finish_all());
                ZM_LOG_INFO("vehicle_speed: stream %d: %d measured; not measured: %d seen too briefly, %d moved too little, %d partly hidden, %d too uncertain",
                            stream, m.count(Outcome::Measured), m.count(Outcome::TooFewFrames), m.count(Outcome::TooShort),
                            m.count(Outcome::Blocked), m.count(Outcome::Uncertain));
            }
        }
        for (const auto& [stream, readings] : last) publish(s, stream, readings);
    }
    delete ctx;
    plugin->instance = nullptr;
}

void on_frame(zm_plugin_t* plugin, const void* buf, size_t size) {
    auto* ctx = static_cast<Ctx*>(plugin ? plugin->instance : nullptr);
    if (!ctx) return;
    if (ctx->host && ctx->host->on_frame) ctx->host->on_frame(ctx->host_ctx, buf, size);
    if (!buf || size < sizeof(zm_frame_hdr_t) || !ctx->state->running.load()) return;
    const auto* h = static_cast<const zm_frame_hdr_t*>(buf);
    const int stream = static_cast<int>(h->stream_id);
    std::vector<Reading> out;
    {
        std::lock_guard<std::mutex> lock(ctx->state->mutex);
        const auto it = ctx->state->meters.find(stream);
        if (it == ctx->state->meters.end()) return;
        out = it->second.finish(h->pts_usec);
    }
    publish(*ctx->state, stream, out);
}

}  // namespace

extern "C" ZM_PLUGIN_EXPORT void zm_plugin_init(zm_plugin_t* plugin) {
    if (!plugin) return;
    plugin->version = 1;
    plugin->type = ZM_PLUGIN_PROCESS;
    plugin->instance = nullptr;
    plugin->start = start;
    plugin->stop = stop;
    plugin->on_frame = on_frame;
}
