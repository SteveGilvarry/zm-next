// test_motion_gate_plugin.cpp - the built plugin: which pictures it passes on, and what
// it says about them.
#include "../../common/tests/loaded_plugin.hpp"

#include <gtest/gtest.h>

#include <cstring>

using nlohmann::json;

namespace {

struct Gate : LoadedPlugin {
    bool start(json cfg) {
        cfg["frame_width"] = cfg["frame_height"] = 64;
        return load("motion_gate", cfg);
    }
    // True if the gate passed it on.
    bool picture(double seconds, uint8_t level) {
        std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + 64 * 64, level);
        zm_frame_hdr_t h{};
        h.hw_type = ZM_FRAME_GRAYSCALE;
        h.bytes = 64 * 64;
        h.pts_usec = static_cast<uint64_t>(seconds * 1e6 + 0.5);
        std::memcpy(buf.data(), &h, sizeof(h));
        const auto before = forwarded;
        plugin.on_frame(&plugin, buf.data(), buf.size());
        return forwarded > before;
    }
    // How many of `n` pictures of a still scene, 10 a second from `from` on, get through.
    int still(double from, int n) {
        int passed = 0;
        for (int i = 0; i < n; ++i) passed += picture(from + i / 10.0, 90);
        return passed;
    }
};

}  // namespace

TEST(MotionGatePlugin, AStillSceneStaysShutByDefault) {
    Gate g;
    ASSERT_TRUE(g.start({{"cooldown_frames", 2}}));
    g.still(0, 1);   // the first picture always gets through
    EXPECT_EQ(g.still(0.1, 600), 0);
    EXPECT_TRUE(g.published.empty());
    EXPECT_TRUE(g.picture(61, 200));
    ASSERT_EQ(g.published.size(), 1u);
    EXPECT_EQ(g.published[0]["type"], "motion");
    EXPECT_EQ(g.published[0]["changed"], 256);
}

TEST(MotionGatePlugin, ProbesPassNowAndThen) {
    Gate g;
    ASSERT_TRUE(g.start({{"cooldown_frames", 0}, {"probe_interval", 5}}));
    g.still(0, 1);
    EXPECT_EQ(g.still(0.1, 600), 12);   // a minute
    EXPECT_TRUE(g.published.empty());   // none of them moved
}

TEST(MotionGatePlugin, ProbesGoOnWhenTheClockGoesBack) {
    Gate g;
    ASSERT_TRUE(g.start({{"cooldown_frames", 0}, {"probe_interval", 5}}));
    g.still(1000, 100);
    EXPECT_EQ(g.still(0, 100), 2);
}

TEST(MotionGatePlugin, CanKeepItsMovementToItself) {
    Gate g;
    ASSERT_TRUE(g.start({{"motion_events", false}, {"cooldown_frames", 0}}));
    g.still(0, 10);
    EXPECT_TRUE(g.picture(1, 200));   // it still opens
    EXPECT_FALSE(g.picture(1.1, 200));
    EXPECT_TRUE(g.published.empty());
}

// What the detector found in the last picture it got may be the start of something.
TEST(MotionGatePlugin, OpensAgainWhenTheDetectorAsks) {
    Gate g;
    ASSERT_TRUE(g.start({{"cooldown_frames", 3}, {"probe_interval", 5}}));
    g.still(0, 1);
    ASSERT_EQ(g.still(0.1, 40), 0);
    ASSERT_TRUE(g.picture(5.5, 90));  // a probe
    json found = {{"type", "detection"}, {"detections", json::array({{{"label", "person"}, {"tentative", true}}})}};
    g.send(found);
    EXPECT_EQ(g.still(5.6, 40), 0);
    found["look_again"] = true;
    g.send(found);
    EXPECT_EQ(g.still(9.7, 40), 4);   // the next one and the cooldown
}
