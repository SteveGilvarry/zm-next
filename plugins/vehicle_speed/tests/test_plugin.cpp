// Drives the built plugin through its C ABI with a stub host.
#include "sim_camera.hpp"
#include "zm/dl_compat.hpp"
#include "zm_plugin.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;


namespace {

struct Host {
    void* handle = nullptr;
    zm_plugin_t plugin{};
    zm_host_api_t api{};
    void (*cb)(void*, const char*) = nullptr;
    void* user = nullptr;
    std::vector<json> published;
    std::string logs;
    std::size_t forwarded = 0;

    static Host* self(void* h) { return static_cast<Host*>(h); }

    bool start(const std::string& cfg) {
        const fs::path p = fs::path(TEST_CMAKE_BINARY_DIR) / "plugins" / "vehicle_speed" / (std::string("vehicle_speed") + ZM_PLUGIN_EXT);
        handle = zm_dlopen(p.string().c_str());
        if (!handle) return false;
        auto init = (void (*)(zm_plugin_t*))zm_dlsym(handle, "zm_plugin_init");
        if (!init) return false;
        init(&plugin);
        api.log = [](void* h, zm_log_level_t, const char* m) { self(h)->logs += std::string(m) + "\n"; };
        api.publish_evt = [](void* h, const char* e) { self(h)->published.push_back(json::parse(e)); };
        api.on_frame = [](void* h, const void*, size_t) { ++self(h)->forwarded; };
        api.subscribe_evt = [](void* h, void (*cb)(void*, const char*), void* user) -> void* {
            self(h)->cb = cb; self(h)->user = user; return h;
        };
        api.unsubscribe_evt = [](void* h, void*) { self(h)->cb = nullptr; };
        return plugin.start(&plugin, &api, this, cfg.c_str()) == 0;
    }
    void frame(uint32_t stream, uint64_t pts) {
        zm_frame_hdr_t h{};
        h.stream_id = stream; h.pts_usec = pts;
        plugin.on_frame(&plugin, &h, sizeof h);
    }
    void stop() { if (plugin.instance) plugin.stop(&plugin); }
    ~Host() { if (handle) { stop(); zm_dlclose(handle); } }
};

sim::Camera camera() { sim::Camera c; c.angle_deg = 30; return c; }

json config(const sim::Camera& c) {
    const auto cal = sim::calibration(c, 0, 16, 4, 12);
    json points = json::array(), lines = json::array();
    for (const auto& p : cal.points) points.push_back({{"image", {p.image.x, p.image.y}}, {"road", {p.road.x, p.road.y}}});
    for (const auto& l : cal.straight_lines) {
        json line = json::array();
        for (const auto& p : l) line.push_back({p.x, p.y});
        lines.push_back(line);
    }
    return {{"calibration", {{"frame", {cal.frame_w, cal.frame_h}}, {"points", points}, {"straight_lines", lines}}}};
}

// One car at 50 km/h, seen by a detector running on a half-size stream.
uint64_t drive(Host& h, const sim::Camera& c, const std::string& label = "car", int stream = 0) {
    uint64_t last = 0;
    for (const auto& s : sim::drive(c, {})) {
        h.cb(h.user, json{{"type", "tracked_detection"}, {"stream_id", stream}, {"pts_usec", s.pts},
                          {"frame_w", c.w / 2}, {"frame_h", c.h / 2},
                          {"detections", {{{"label", label}, {"confidence", 0.9}, {"class_id", 2}, {"track_id", 7},
                                           {"bbox", {s.box.x / 2, s.box.y / 2, s.box.w / 2, s.box.h / 2}}}}}}.dump().c_str());
        last = s.pts;
    }
    return last;
}

}  // namespace

TEST(VehicleSpeedPlugin, PublishesOneReadingOnceTheCarHasGone) {
    const auto c = camera();
    Host h;
    ASSERT_TRUE(h.start(config(c).dump()));
    const uint64_t last = drive(h, c);
    // No detections are sent once the road is empty, so frames have to close the pass.
    for (int i = 1; i <= 50; ++i) h.frame(0, last + i * 40000);
    EXPECT_EQ(h.forwarded, 50u);
    ASSERT_EQ(h.published.size(), 1u);
    const auto& e = h.published[0];
    EXPECT_EQ(e["type"], "vehicle_speed");
    EXPECT_EQ(e["track_id"], 7);
    EXPECT_EQ(e["stream_id"], 0);
    EXPECT_EQ(e["label"], "car");
    EXPECT_EQ(e["direction"], "forward");
    EXPECT_NEAR(e["kmh"].get<double>(), 50, 1.5);
    EXPECT_GT(e["margin_kmh"].get<double>(), 0);
    EXPECT_FALSE(e.contains("over_limit"));   // no limit configured
    h.stop();
    EXPECT_EQ(h.published.size(), 1u);
}

// 49 is under the reading of about 50, but by less than its margin.
TEST(VehicleSpeedPlugin, MarksReadingsClearlyOverTheLimitButReportsAll) {
    const auto c = camera();
    for (double limit : {40., 49., 60.}) {
        Host h;
        auto cfg = config(c);
        cfg["limit_kmh"] = limit;
        ASSERT_TRUE(h.start(cfg.dump()));
        drive(h, c);
        h.stop();   // stopping reports a pass still in progress
        ASSERT_EQ(h.published.size(), 1u);
        if (limit == 49) EXPECT_GT(h.published[0]["kmh"].get<double>(), limit);
        EXPECT_EQ(h.published[0]["over_limit"], limit == 40) << h.published[0];
        EXPECT_EQ(h.published[0]["limit_kmh"], limit);
    }
}

TEST(VehicleSpeedPlugin, SpeedFactorScalesReadings) {
    const auto c = camera();
    Host h;
    auto cfg = config(c);
    cfg["speed_factor"] = 1.1;
    ASSERT_TRUE(h.start(cfg.dump()));
    drive(h, c);
    h.stop();
    ASSERT_EQ(h.published.size(), 1u);
    EXPECT_NEAR(h.published[0]["kmh"].get<double>(), 55, 1.7);
}

TEST(VehicleSpeedPlugin, IgnoresOtherClassesAndStreams) {
    const auto c = camera();
    Host h;
    auto cfg = config(c);
    cfg["stream_id"] = 1;
    ASSERT_TRUE(h.start(cfg.dump()));
    drive(h, c, "person", 1);
    drive(h, c, "car", 0);
    h.stop();
    EXPECT_TRUE(h.published.empty());
}

TEST(VehicleSpeedPlugin, BadConfigLogsAnErrorAndStillPassesFrames) {
    const auto c = camera();
    auto few = config(c), same = config(c), zone = config(c), factor = config(c);
    few["calibration"]["points"].erase(3);
    while (few["calibration"]["points"].size() > 3) few["calibration"]["points"].erase(0);
    for (auto& p : same["calibration"]["points"]) p["road"] = {1, 1};
    zone["zone"] = {{1, 2}, {3, 4}};
    factor["speed_factor"] = 0;
    for (const std::string& cfg : {std::string("{}"), std::string("not json"), few.dump(), same.dump(), zone.dump(), factor.dump(),
                                   std::string(R"({"calibration":{"frame":"big","points":7}})")}) {
        Host h;
        ASSERT_TRUE(h.start(cfg)) << cfg;
        EXPECT_NE(h.logs.find("no speeds will be measured"), std::string::npos) << cfg << "\n" << h.logs;
        h.frame(0, 1);
        EXPECT_EQ(h.forwarded, 1u);
        if (h.cb) drive(h, c);
        h.stop();
        EXPECT_TRUE(h.published.empty());
    }
}

TEST(VehicleSpeedPlugin, SurvivesMalformedEvents) {
    const auto c = camera();
    Host h;
    ASSERT_TRUE(h.start(config(c).dump()));
    for (const char* e : {"", "[]", "{", R"({"type":"tracked_detection"})", R"({"type":5})",
                          R"({"type":"tracked_detection","detections":[1,{"track_id":"x"},{"track_id":3,"label":"car","bbox":["a",1,2,3]},{"track_id":3,"label":"car","bbox":[1]}]})",
                          R"({"type":"tracked_detection","pts_usec":"soon","detections":[]})"})
        h.cb(h.user, e);
    drive(h, c);
    h.stop();
    EXPECT_EQ(h.published.size(), 1u);
}
