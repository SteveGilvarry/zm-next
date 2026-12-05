// test_box_frame_size.cpp - plugins that pass boxes on keep the detector's
// frame_w/frame_h. Detection usually runs on the sub stream while zm-api draws
// over the main stream, so a box is only placeable with the size of its frame.
#include <gtest/gtest.h>
#include "zm_plugin.h"
#include "zm/dl_compat.hpp"
#include <nlohmann/json.hpp>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

// One loaded plugin with a stub host: its event subscription and what it publishes.
struct Loaded {
    void* handle = nullptr;
    zm_plugin_t plugin{};
    zm_host_api_t host{};
    void (*cb)(void*, const char*) = nullptr;
    void* user = nullptr;
    std::vector<json> published;

    static Loaded* self(void* host_ctx) { return static_cast<Loaded*>(host_ctx); }
    static void log(void*, zm_log_level_t, const char* msg) { printf("%s\n", msg); }
    static void publish(void* hc, const char* ev) { self(hc)->published.push_back(json::parse(ev)); }
    static void on_frame(void*, const void*, size_t) {}
    static void* subscribe(void* hc, void (*cb)(void*, const char*), void* user) {
        self(hc)->cb = cb;
        self(hc)->user = user;
        return hc;
    }
    static void unsubscribe(void* hc, void*) { self(hc)->cb = nullptr; }

    bool load(const std::string& kind, const json& cfg) {
        const fs::path p = fs::path(TEST_CMAKE_BINARY_DIR) / "plugins" / kind / (kind + ZM_PLUGIN_EXT);
        handle = zm_dlopen(p.string().c_str());
        if (!handle) return false;
        auto init = (void (*)(zm_plugin_t*))zm_dlsym(handle, "zm_plugin_init");
        if (!init) return false;
        init(&plugin);
        host.log = log;
        host.publish_evt = publish;
        host.on_frame = on_frame;
        host.subscribe_evt = subscribe;
        host.unsubscribe_evt = unsubscribe;
        return plugin.start(&plugin, &host, this, cfg.dump().c_str()) == 0 && cb;
    }
    void send(const json& ev) { cb(user, ev.dump().c_str()); }
    std::vector<json> of_type(const std::string& type) const {
        std::vector<json> out;
        for (const auto& e : published)
            if (e.value("type", std::string()) == type) out.push_back(e);
        return out;
    }
    ~Loaded() {
        if (handle) {
            plugin.stop(&plugin);
            zm_dlclose(handle);
        }
    }
};

constexpr uint64_t kFrameUsec = 100000;  // 10 fps

json detection(uint64_t pts) {
    return {{"type", "detection"}, {"stream_id", 1}, {"pts_usec", pts}, {"frame_w", 640}, {"frame_h", 360},
            {"detections", json::array({{{"label", "person"}, {"confidence", 0.9}, {"class_id", 0},
                                         {"bbox", {100 + pts / kFrameUsec, 80, 60, 180}}}})}};
}

void expect_frame_size(const json& ev) {
    EXPECT_EQ(ev.value("frame_w", 0), 640) << ev.dump();
    EXPECT_EQ(ev.value("frame_h", 0), 360) << ev.dump();
}

}  // namespace

// detection -> tracker -> tracked_detection -> alert_policy -> alert.
TEST(BoxFrameSize, TrackerAndAlertPolicyKeepIt) {
    Loaded tracker, alerts;
    ASSERT_TRUE(tracker.load("tracker", json::object()));
    ASSERT_TRUE(alerts.load("alert_policy", json::object()));

    for (uint64_t n = 0; n < 10; ++n) tracker.send(detection(n * kFrameUsec));
    const auto tracked = tracker.of_type("tracked_detection");
    ASSERT_FALSE(tracked.empty());
    for (const auto& t : tracked) {
        expect_frame_size(t);
        alerts.send(t);
    }
    const auto fired = alerts.of_type("alert");
    ASSERT_FALSE(fired.empty()) << "a confirmed person track should raise an alert";
    expect_frame_size(fired.front());
    EXPECT_TRUE(fired.front().contains("bbox"));
}

// pose -> analytics_rules fall rule -> analytics(fall) with the pose's bbox.
TEST(BoxFrameSize, FallRuleKeepsIt) {
    Loaded rules;
    ASSERT_TRUE(rules.load("analytics_rules",
                           {{"rules", json::array({{{"name", "fall"}, {"type", "fall"}, {"seconds", 1},
                                                    {"require_upright", false}}})}}));
    // Someone lying on the floor, head to the left (COCO-17 keypoint order).
    const float cx = 320, cy = 300;
    json kpts = json::array();
    for (int k = 0; k < 17; ++k) kpts.push_back({{"x", 0}, {"y", 0}, {"v", 0}});
    auto set = [&](int k, float x, float y) { kpts[k] = {{"x", x}, {"y", y}, {"v", 0.9}}; };
    set(0, cx - 80, cy + 2);    // nose
    set(5, cx - 50, cy - 10);   // shoulders
    set(6, cx - 50, cy + 10);
    set(11, cx + 10, cy - 8);   // hips
    set(12, cx + 10, cy + 8);
    const json person = {{"confidence", 0.9}, {"bbox", {cx - 90, cy - 30, 180, 60}}, {"keypoints", kpts}};
    for (uint64_t n = 0; n < 20; ++n)
        rules.send({{"type", "pose"}, {"stream_id", 1}, {"pts_usec", n * kFrameUsec}, {"frame_w", 640},
                    {"frame_h", 360}, {"persons", json::array({person})}});

    const auto out = rules.of_type("analytics");
    ASSERT_FALSE(out.empty()) << "lying still for 2 s should fire the 1 s fall rule";
    EXPECT_EQ(out.front().value("rule_type", std::string()), "fall");
    expect_frame_size(out.front());
}
