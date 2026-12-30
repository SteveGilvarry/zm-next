// The sound rule, driven through the built plugin with a stub host.
#include "zm/dl_compat.hpp"
#include "zm_plugin.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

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
    std::vector<json> alarms;

    static Host* self(void* h) { return static_cast<Host*>(h); }

    // A 100 x 100 zone in the corner, and five seconds, unless `rule` says otherwise.
    explicit Host(const json& rule = json::object()) {
        const fs::path p = fs::path(TEST_CMAKE_BINARY_DIR) / "plugins" / "analytics_rules" / (std::string("analytics_rules") + ZM_PLUGIN_EXT);
        handle = zm_dlopen(p.string().c_str());
        if (!handle) return;
        ((void (*)(zm_plugin_t*))zm_dlsym(handle, "zm_plugin_init"))(&plugin);
        api.log = [](void*, zm_log_level_t, const char*) {};
        api.publish_evt = [](void* h, const char* e) { self(h)->alarms.push_back(json::parse(e)); };
        api.on_frame = [](void*, const void*, size_t) {};
        api.subscribe_evt = [](void* h, void (*cb)(void*, const char*), void* user) -> void* {
            self(h)->cb = cb; self(h)->user = user; return h;
        };
        api.unsubscribe_evt = [](void* h, void*) { self(h)->cb = nullptr; };
        json r = {{"name", "scream at the door"}, {"type", "sound"}, {"sounds", {"Screaming", "Glass"}},
                  {"classes", {"person"}}, {"seconds", 5}, {"polygon", {{0, 0}, {100, 0}, {100, 100}, {0, 100}}}};
        r.update(rule);
        if (!r["polygon"].is_array()) r.erase("polygon");
        plugin.start(&plugin, &api, this, json{{"rules", {r}}}.dump().c_str());
    }
    ~Host() {
        if (!handle) return;
        if (plugin.instance) plugin.stop(&plugin);
        zm_dlclose(handle);
    }

    void hear(double sec, const std::string& sound, double confidence = 0.6) {
        cb(user, json{{"type", "audio_event"}, {"stream_id", 0}, {"pts_usec", static_cast<uint64_t>(sec * 1e6)},
                      {"events", {{{"label", "Speech"}, {"confidence", 0.9}},
                                  {{"label", sound}, {"confidence", confidence}}}}}.dump().c_str());
    }
    // Feet at (x, 80).
    void see(double sec, int track = 7, double x = 50, const std::string& label = "person", int stream = 1) {
        cb(user, json{{"type", "tracked_detection"}, {"stream_id", stream}, {"pts_usec", static_cast<uint64_t>(sec * 1e6)},
                      {"detections", {{{"label", label}, {"confidence", 0.9}, {"class_id", 0}, {"track_id", track},
                                       {"bbox", {x - 10, 30, 20, 50}}}}}}.dump().c_str());
    }
};

}  // namespace

TEST(SoundRule, FiresWhenSomeoneInTheZoneIsThereForTheSound) {
    Host h;
    ASSERT_TRUE(h.cb);
    h.see(10);
    h.hear(12, "Screaming");
    ASSERT_EQ(h.alarms.size(), 1u);
    const auto& a = h.alarms[0];
    EXPECT_EQ(a["type"], "analytics");
    EXPECT_EQ(a["rule"], "scream at the door");
    EXPECT_EQ(a["rule_type"], "sound");
    EXPECT_EQ(a["sound"], "Screaming");
    EXPECT_EQ(a["sound_confidence"], 0.6);
    EXPECT_EQ(a["label"], "person");
    EXPECT_EQ(a["track_id"], 7);
    EXPECT_EQ(a["stream_id"], 1);
    EXPECT_EQ(a["pts_usec"], 12000000);
}

TEST(SoundRule, FiresWhenSomeoneComesSoonAfterTheSound) {
    Host h;
    h.hear(10, "Glass");
    EXPECT_TRUE(h.alarms.empty());
    h.see(14);
    ASSERT_EQ(h.alarms.size(), 1u);
    EXPECT_EQ(h.alarms[0]["sound"], "Glass");
    EXPECT_EQ(h.alarms[0]["pts_usec"], 14000000);
}

TEST(SoundRule, NeedsBothWithinTheTime) {
    Host h;
    h.see(10);
    h.hear(15.1, "Screaming");
    h.see(30);
    EXPECT_TRUE(h.alarms.empty());
}

TEST(SoundRule, IgnoresOtherSoundsObjectsAndPlaces) {
    Host h;
    h.hear(10, "Dog");               // Speech is in every event too
    h.see(10);
    EXPECT_TRUE(h.alarms.empty());
    Host car;
    car.hear(10, "Screaming");
    car.see(10, 7, 50, "car");
    car.see(10, 7, 200);             // outside
    EXPECT_TRUE(car.alarms.empty());
}

// audio_detect repeats a sound in every window, and the tracker sends every frame.
TEST(SoundRule, FiresOncePerSound) {
    Host h;
    for (int i = 0; i < 100; ++i) {
        h.see(10 + i * 0.1);
        if (i % 10 == 0) h.hear(10 + i * 0.1, "Screaming");
    }
    EXPECT_EQ(h.alarms.size(), 1u);
    for (int i = 0; i < 100; ++i) h.see(20 + i * 0.1);
    h.hear(30, "Screaming");         // more than five seconds later is a new one
    EXPECT_EQ(h.alarms.size(), 2u);
}

TEST(SoundRule, FiresAgainForSomeoneElseWhileTheSoundGoesOn) {
    Host h;
    for (int t = 10; t < 40; ++t) h.hear(t, "Screaming");
    h.see(12, 7);
    h.see(30, 8);
    ASSERT_EQ(h.alarms.size(), 2u);
    EXPECT_EQ(h.alarms[1]["track_id"], 8);
}

// Sound takes a window to classify, so it arrives after the video of the same moment.
TEST(SoundRule, GoesByTheTimeOfTheSoundNotItsArrival) {
    Host h({{"seconds", 1}});
    for (int i = 0; i <= 80; ++i) h.see(10 + i * 0.1);
    h.hear(12, "Screaming");
    EXPECT_EQ(h.alarms.size(), 1u);
}

TEST(SoundRule, WorksWithoutAZone) {
    Host h({{"polygon", "none"}});
    h.hear(10, "Screaming");
    h.see(10, 7, 500);
    EXPECT_EQ(h.alarms.size(), 1u);
}

// The stream is the picture's. The sound may come with another stream of the camera.
TEST(SoundRule, KeepsToItsStream) {
    Host h({{"stream_id", 1}});
    h.hear(10, "Screaming");
    h.see(10, 7, 50, "person", 2);
    EXPECT_TRUE(h.alarms.empty());
    h.see(10, 7, 50, "person", 1);
    EXPECT_EQ(h.alarms.size(), 1u);
}
