// test_cpu_picture.cpp - the CPU gate and tensor for a decoded YUV 4:2:0 picture.
#include "cpu_picture.hpp"
#include "grid_motion.hpp"

#include <gtest/gtest.h>
#include <cmath>
#include <vector>

using namespace zm::hw;

namespace {
// A picture with padded rows, as decoders return them.
struct Picture {
    int w, h, stride;
    std::vector<uint8_t> y, u, v;
    Picture(int w_, int h_, uint8_t luma = 100, uint8_t cb = 128, uint8_t cr = 128)
        : w(w_), h(h_), stride(w_ + 32), y(stride * h_, luma), u(stride * h_, cb), v(stride * h_, cr) {}
    void fill(int x0, int y0, int bw, int bh, uint8_t luma) {
        for (int j = y0; j < y0 + bh; ++j)
            for (int i = x0; i < x0 + bw; ++i) y[j * stride + i] = luma;
    }
    Yuv420 view(bool full = false) const { return {y.data(), u.data(), v.data(), stride, stride, stride, w, h, full}; }
};

std::vector<Region> step(GridMotion& g, const Picture& p, const GridMotion::Params& q) {
    return g.update(p.y.data(), p.stride, p.w, p.h, q);
}
}  // namespace

TEST(GridMotion, FirstPictureIsQuiet) {
    GridMotion g;
    EXPECT_TRUE(step(g, Picture(640, 360, 200), {}).empty());
    EXPECT_TRUE(step(g, Picture(640, 360, 200), {}).empty());
}

TEST(GridMotion, OneBoxAroundEverythingThatMovedWithAMargin) {
    GridMotion g;
    Picture p(640, 360);
    step(g, p, {});
    p.fill(80, 80, 80, 80, 220);
    p.fill(400, 240, 80, 40, 220);
    const auto r = step(g, p, {});
    ASSERT_EQ(r.size(), 1u);
    // 80..480 by 80..280, and a fifth on each side.
    EXPECT_EQ(r[0].x, 0);
    EXPECT_EQ(r[0].y, 40);
    EXPECT_EQ(r[0].w, 560);
    EXPECT_EQ(r[0].h, 280);
    EXPECT_EQ(g.stats().cells, 80 * 45);
    EXPECT_EQ(g.stats().changed, 100 + 50);
    EXPECT_EQ(g.stats().hist[63], 150u);
}

TEST(GridMotion, OneRegionPerMoverWhenAsked) {
    GridMotion g;
    GridMotion::Params q;
    q.per_mover = true;
    Picture p(640, 360);
    step(g, p, q);
    p.fill(80, 80, 80, 80, 220);
    p.fill(400, 240, 80, 40, 220);
    const auto r = step(g, p, q);
    ASSERT_EQ(r.size(), 2u);
    EXPECT_EQ(r[0].x, 64);
    EXPECT_EQ(r[1].x, 384);
}

TEST(GridMotion, SmallChangesAndNewSizesAreQuiet) {
    GridMotion g;
    Picture p(640, 360);
    step(g, p, {});
    p.fill(0, 0, 16, 16, 220);   // 4 cells; the default needs 9 at this size
    EXPECT_TRUE(step(g, p, {}).empty());
    EXPECT_TRUE(step(g, Picture(1280, 720, 250), {}).empty());
}

TEST(CpuPicture, GreyLevelsInBothRanges) {
    std::vector<float> chw;
    Picture p(64, 64, 235);
    yuv420_to_chw(p.view(false), {}, 64, chw);
    EXPECT_NEAR(chw[0], 1.0f, 0.01f);
    Picture q(64, 64, 128);
    yuv420_to_chw(q.view(true), {}, 64, chw);
    EXPECT_NEAR(chw[0], 128 / 255.f, 0.003f);
    EXPECT_NEAR(chw[64 * 64], 128 / 255.f, 0.003f);
}

TEST(CpuPicture, ColourPlanesAreRedGreenBlue) {
    std::vector<float> chw;
    Picture p(64, 64, 81, 90, 240);   // BT.601 red
    yuv420_to_chw(p.view(), {}, 64, chw);
    const size_t mid = 32 * 64 + 32, plane = 64 * 64;
    EXPECT_GT(chw[mid], 0.95f);
    EXPECT_LT(chw[mid + plane], 0.05f);
    EXPECT_LT(chw[mid + 2 * plane], 0.05f);
}

TEST(CpuPicture, WidePictureIsPaddedAboveAndBelow) {
    std::vector<float> chw;
    Picture p(640, 360, 235);
    const auto t = yuv420_to_chw(p.view(), {}, 640, chw);
    ASSERT_TRUE(t.ok);
    EXPECT_EQ(t.lb.pad_y, 140);
    EXPECT_FLOAT_EQ(chw[139 * 640 + 300], 114 / 255.f);
    EXPECT_NEAR(chw[140 * 640 + 300], 1.0f, 0.01f);
    EXPECT_NEAR(chw[499 * 640 + 300], 1.0f, 0.01f);
    EXPECT_FLOAT_EQ(chw[500 * 640 + 300], 114 / 255.f);
}

TEST(CpuPicture, ARegionShowsOnlyThatPartOfThePicture) {
    std::vector<float> chw;
    Picture p(640, 360, 16);
    p.fill(200, 100, 64, 64, 235);
    const auto t = yuv420_to_chw(p.view(), {201, 101, 63, 63}, 128, chw);
    ASSERT_TRUE(t.ok);
    EXPECT_EQ(t.org_x, 200);   // from an even position, as chroma needs
    EXPECT_EQ(t.org_y, 100);
    float lowest = 1;
    for (size_t i = 0; i < 128 * 128; ++i) lowest = std::min(lowest, chw[i]);
    EXPECT_GT(lowest, 0.4f);   // white or padding, nothing from the dark surroundings
    EXPECT_FALSE(yuv420_to_chw(p.view(), {640, 0, 64, 64}, 128, chw).ok);
}
