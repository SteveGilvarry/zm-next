#include "../motion_diff.hpp"

#include <gtest/gtest.h>
#include <algorithm>
#include <vector>
#include <cstdint>

using namespace zm::motiongate;

TEST(MotionDiffTest, DownsampleGrayPicksEveryNthPixel) {
    // 4x2 gray ramp 0..7; step 2 -> samples at x=0,2 ; y=0 -> {0,2}, y... step 2 only y=0.
    std::vector<uint8_t> img = {0, 1, 2, 3, 4, 5, 6, 7};
    std::vector<uint8_t> out;
    int dw = 0, dh = 0;
    downsample_luma(img.data(), PixFmt::GRAY8, 4, 2, 2, out, dw, dh);
    EXPECT_EQ(dw, 2);
    EXPECT_EQ(dh, 1);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0], 0);  // (0,0)
    EXPECT_EQ(out[1], 2);  // (2,0)
}

TEST(MotionDiffTest, RgbLumaWeighted) {
    // One white pixel -> luma ~255; one black -> 0.
    std::vector<uint8_t> img = {255, 255, 255, 0, 0, 0};
    std::vector<uint8_t> out;
    int dw = 0, dh = 0;
    downsample_luma(img.data(), PixFmt::RGB24, 2, 1, 1, out, dw, dh);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_GE(out[0], 250);   // white
    EXPECT_EQ(out[1], 0);     // black
}

TEST(MotionDiffTest, CountChangedThresholds) {
    std::vector<uint8_t> a = {10, 10, 10, 10};
    std::vector<uint8_t> b = {10, 40, 12, 100};  // deltas 0,30,2,90
    // threshold 20 -> only deltas >20 count: 30 and 90 -> 2
    EXPECT_EQ(count_changed(a, b, 20), 2);
    // threshold 100 -> none
    EXPECT_EQ(count_changed(a, b, 100), 0);
    // size mismatch -> -1
    std::vector<uint8_t> c = {1, 2, 3};
    EXPECT_EQ(count_changed(a, c, 5), -1);
}

TEST(MotionDiffTest, IdenticalFramesNoChange) {
    std::vector<uint8_t> a(100, 128);
    std::vector<uint8_t> b(100, 128);
    EXPECT_EQ(count_changed(a, b, 0), 0);
}

namespace {

// On what share of the pictures the default gate fires for a flat box going right at
// `speed` pixels a second over a flat ground: 640x360, 25 pictures a second, 4 seconds.
double fires(double background, int width, int height, double speed) {
    Reference ref(background);
    int fired = 0;
    for (int i = 0; i < 100; ++i) {
        const int left = 20 + static_cast<int>(speed * i / 25);
        std::vector<uint8_t> img(640 * 360, 90), cur;
        for (int y = 131; y < 131 + height; ++y)
            for (int x = left; x < std::min(640, left + width); ++x) img[static_cast<size_t>(y) * 640 + x] = 150;
        int dw = 0, dh = 0;
        downsample_luma(img.data(), PixFmt::GRAY8, 640, 360, 4, cur, dw, dh);
        fired += ref.changed(cur, 20, i / 25.0) >= 50;
    }
    return fired / 100.0;
}

}  // namespace

TEST(ReferenceTest, SlowAndSmallShowsAgainstTheAverageOnly) {
    EXPECT_EQ(fires(0, 30, 90, 20), 0);
    EXPECT_EQ(fires(0, 20, 60, 60), 0);
    EXPECT_GT(fires(2, 30, 90, 20), 0.8);
    EXPECT_GT(fires(2, 20, 60, 60), 0.8);
}

TEST(ReferenceTest, TheAverageMissesNothingThePictureBeforeShows) {
    for (const double speed : {20.0, 60.0, 120.0, 240.0})
        EXPECT_GE(fires(2, 12, 36, speed), fires(0, 12, 36, speed)) << speed;
}

TEST(ReferenceTest, AStillPictureNeverDiffersAndAChangeWearsOff) {
    Reference ref(2);
    const std::vector<uint8_t> dark(100, 50), light(100, 150);
    EXPECT_EQ(ref.changed(dark, 20, 0), -1);
    for (int i = 1; i < 50; ++i) EXPECT_EQ(ref.changed(dark, 20, i / 25.0), 0);
    int shown = 0;
    for (int i = 50; i < 250; ++i) shown += ref.changed(light, 20, i / 25.0) == 100;
    EXPECT_NEAR(shown / 25.0, 3.2, 0.1);   // seconds: from 100 apart to 20 is 1.6 times the 2 s
    EXPECT_EQ(ref.changed(light, 20, 1), 0);   // the clock went back
}
