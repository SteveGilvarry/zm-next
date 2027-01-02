// test_motion_pixel_diff.cpp - how many pixels differ from the background.
#include "../motion_pixel_diff.hpp"

#include <gtest/gtest.h>

namespace {

int changed(uint8_t background, uint8_t now) {
    PixelDifferenceDetector d;
    MotionConfig c;
    d.initialize(64, 48, c);
    d.detectMotion(std::vector<uint8_t>(64 * 48, background).data(), {});
    return d.detectMotion(std::vector<uint8_t>(64 * 48, now).data(), {}).totalMotionPixels;
}

}  // namespace

TEST(MotionPixelDiff, DarkerCountsLikeLighter) {
    EXPECT_EQ(changed(100, 130), 64 * 48);
    EXPECT_EQ(changed(100, 70), 64 * 48);
    EXPECT_EQ(changed(100, 101), 0);
    EXPECT_EQ(changed(100, 99), 0);   // it was 255 away
    EXPECT_EQ(changed(250, 10), 64 * 48);
}
