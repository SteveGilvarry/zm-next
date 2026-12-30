// test_motion_gate_plugin.cpp - the built plugin: which pictures it passes on, and what
// it says about them.
#include "../../common/tests/loaded_plugin.hpp"

#include <gtest/gtest.h>

#include <cstring>
#include <random>

using nlohmann::json;

namespace {

struct Gate : LoadedPlugin {
    bool start(json cfg, int width = 64, int height = 64) {
        cfg["frame_width"] = width;
        cfg["frame_height"] = height;
        return load("motion_gate", cfg);
    }
    // True if the gate passed it on.
    bool picture(double seconds, uint8_t level) { return picture(seconds, std::vector<uint8_t>(64 * 64, level)); }
    bool picture(double seconds, const std::vector<uint8_t>& luma) {
        std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t));
        buf.insert(buf.end(), luma.begin(), luma.end());
        zm_frame_hdr_t h{};
        h.hw_type = ZM_FRAME_GRAYSCALE;
        h.bytes = static_cast<uint32_t>(luma.size());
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

// On how many of 20 looks, 5 a second, the gate sees somebody who walks alone: `share`
// of the picture's height, a third as wide, at its own height a second. With `speckle`, that many single points that change besides.
int walks(json cfg, int width, int height, int share, int speckle = 0) {
    Gate g;
    cfg["cooldown_frames"] = 0;
    if (!g.start(cfg, width, height)) return -1;
    const int tall = height / share;
    std::mt19937 at(1);
    for (int i = 0; i < 100; ++i) {
        std::vector<uint8_t> img(static_cast<size_t>(width) * height, 90);
        for (int n = 0; n < speckle; ++n) img[at() % img.size()] = 140;
        if (share <= height)
            for (int y = height / 2; y < height / 2 + tall; ++y)
                for (int x = 0; x < tall / 3; ++x) img[static_cast<size_t>(y) * width + width / 8 + tall * i / 25 + x] = 140;
        g.picture(i / 25.0, img);
    }
    return static_cast<int>(g.published.size());
}

}  // namespace

TEST(MotionGatePlugin, SeesSomebodyWhoWalksAloneAtAnyPictureSize) {
    for (const auto& [w, h] : {std::pair{640, 360}, std::pair{1280, 720}, std::pair{1920, 1080}})
        for (int share : {11, 20})   // of the height: 100 and 54 pixels in 1080p
            EXPECT_GE(walks({}, w, h, share), 16) << w << "x" << h << ", 1/" << share;
}

TEST(MotionGatePlugin, SpecksHereAndThereAreNobody) {
    EXPECT_LE(walks({}, 640, 360, 1000, 500), 1);   // about 60 of the 14400 points it looks at change
}

TEST(MotionGatePlugin, YourOwnNumberCountsTheWholePicture) {
    EXPECT_EQ(walks({{"min_changed_pixels", 50}, {"background_seconds", 0}}, 640, 360, 20), 0);
    EXPECT_GE(walks({{"min_changed_pixels", 50}, {"background_seconds", 0}}, 640, 360, 1000, 500), 90);
}

// A branch that sways, or a car that has just parked. An average of the last seconds
// keeps seeing it.
TEST(MotionGatePlugin, SomethingThatStaysOnlyOpensItWhenItComes) {
    Gate g;
    ASSERT_TRUE(g.start({{"cooldown_frames", 2}, {"background_seconds", 2}}));
    std::vector<uint8_t> img(64 * 64, 90);
    g.picture(0, img);
    for (int y = 20; y < 40; ++y)
        for (int x = 20; x < 40; ++x) img[y * 64 + x] = 140;
    int passed = 0;
    for (int i = 1; i <= 100; ++i) passed += g.picture(i / 25.0, img);
    EXPECT_EQ(passed, 3);   // one look and the cooldown
}

TEST(MotionGatePlugin, AStillSceneStaysShutByDefault) {
    Gate g;
    ASSERT_TRUE(g.start({{"cooldown_frames", 2}, {"background_seconds", 0}}));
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
    ASSERT_TRUE(g.start({{"motion_events", false}, {"cooldown_frames", 0}, {"background_seconds", 0}}));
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
