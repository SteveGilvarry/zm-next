// test_cpu_picture.cpp - the CPU gate and tensor for a decoded YUV 4:2:0 picture.
#include "cpu_picture.hpp"
#include "grid_motion.hpp"

#include <gtest/gtest.h>
#include <algorithm>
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

namespace {
GridMotion::Params movers() {
    GridMotion::Params q;
    q.per_mover = true;
    return q;
}
// In how many of `looks` a person `height` pixels high, going across a grey picture, opens the
// gate. A walk, looked at five times a second, unless told otherwise.
int walk(int w, int h, int height, int looks, const GridMotion::Params& q, float kmh = 5, float per_second = 5) {
    GridMotion g;
    int opened = 0;
    for (int i = 0; i <= looks; ++i) {
        Picture p(w, h, 100);
        p.fill(40 + static_cast<int>(static_cast<float>(i * height) * kmh / 3.6f / 1.75f / per_second), h / 2, height / 3, height, 40);
        opened += !step(g, p, q).empty();
    }
    return opened;
}
}  // namespace

TEST(GridMotion, SomebodyWhoWalksAloneOpensTheGateAtAnyPictureSize) {
    for (const auto& [w, h] : {std::pair{640, 360}, std::pair{1280, 720}, std::pair{1920, 1080}, std::pair{3840, 2160}})
        for (int share : {11, 20})   // of the height: 100 and 54 pixels in 1080p
            EXPECT_GE(walk(w, h, h / share, 10, movers()), 7) << w << "x" << h << ", 1/" << share;
    EXPECT_EQ(walk(1920, 1080, 98, 10, {}), 0) << "the one box can do it too now";
}

// Between two looks they go many times their own width.
TEST(GridMotion, SomebodyFastOrSeldomLookedAtOpensTheGateToo) {
    struct Case { int w, h, height; float kmh, per_second; };
    for (const Case& c : {Case{1920, 1080, 96, 5, 1}, {1920, 1080, 54, 5, 1}, {1920, 1080, 100, 10, 1}, {1920, 1080, 100, 10, 2},
                          {1920, 1080, 100, 25, 5}, {1920, 1080, 100, 25, 2}, {640, 360, 33, 5, 1}, {3840, 2160, 150, 5, 1},
                          {3840, 2160, 220, 5, 1}, {3840, 2160, 220, 20, 5}, {3840, 2160, 220, 20, 2}})
        EXPECT_GE(walk(c.w, c.h, c.height, 8, movers(), c.kmh, c.per_second), 7)
            << c.height << " pixels in " << c.h << " lines, " << c.kmh << " km/h, " << c.per_second << " looks a second";
}

TEST(GridMotion, OneRegionPerMover) {
    GridMotion g;
    Picture p(1920, 1080);
    step(g, p, movers());
    p.fill(80, 80, 160, 160, 220);
    p.fill(1200, 640, 160, 160, 220);
    const auto r = step(g, p, movers());
    ASSERT_EQ(r.size(), 2u);
    EXPECT_EQ(r[0].x, 48);
    EXPECT_EQ(r[1].x, 1168);
}

// Noise and the pulse at a keyframe are somewhere else each time.
TEST(GridMotion, ASmallMoverCountsWhenItIsStillThereInTheNextLook) {
    GridMotion g;
    Picture p(1920, 1080);
    step(g, p, movers());
    p.fill(400, 400, 32, 32, 220);
    EXPECT_TRUE(step(g, p, movers()).empty());
    p.fill(1200, 800, 32, 32, 220);
    EXPECT_TRUE(step(g, p, movers()).empty());
    p.fill(1232, 800, 32, 32, 220);
    const auto r = step(g, p, movers());
    ASSERT_EQ(r.size(), 1u);
    EXPECT_NEAR(r[0].x, 1232, 16);
}

// Noise, or a lamp: it comes and it goes, and both are a change in the same place.
TEST(GridMotion, SomethingInOnePictureOnlyDoesNotCountWhenItGoes) {
    GridMotion g;
    Picture p(1920, 1080);
    step(g, p, movers());
    for (int i = 0; i < 6; ++i) {
        p.fill(400, 400, 32, 32, i % 2 ? 100 : 220);
        EXPECT_TRUE(step(g, p, movers()).empty()) << i;
    }
}

// Two groups as small as noise makes them, 100 pixels apart.
TEST(GridMotion, SpecksFurtherApartAreNotAMover) {
    GridMotion g;
    Picture p(1920, 1080);
    step(g, p, movers());
    for (int i = 0; i < 10; ++i) {
        p.fill(400 + 100 * i, 400, 24, 16, 220);
        EXPECT_TRUE(step(g, p, movers()).empty()) << i;
    }
}

TEST(GridMotion, SomethingLargeCountsAtOnce) {
    GridMotion g;
    Picture p(1920, 1080);
    step(g, p, movers());
    p.fill(400, 400, 96, 64, 220);   // 96 cells
    EXPECT_EQ(step(g, p, movers()).size(), 1u);
}

TEST(GridMotion, LightsComingOnAreNotAMoverWithALumaJump) {
    auto q = movers();
    q.luma_jump = 20;
    GridMotion g;
    step(g, Picture(1920, 1080, 40), q);
    EXPECT_TRUE(step(g, Picture(1920, 1080, 120), q).empty());
    EXPECT_EQ(step(g, Picture(1920, 1080, 200), movers()).size(), 1u);
}

TEST(LookRegions, GiveTheDetectorSomeOfWhatIsAroundAMover) {
    const auto r = look_regions({{1000, 500, 40, 10}}, 640, 1920, 1080, 8);
    ASSERT_EQ(r.size(), 1u);
    EXPECT_EQ(r[0].w, 320);
    EXPECT_EQ(r[0].h, 320);
    EXPECT_EQ(r[0].x, 860);
    const auto corner = look_regions({{0, 1070, 40, 10}}, 640, 1920, 1080, 8);
    EXPECT_EQ(corner[0].x, 0);
    EXPECT_EQ(corner[0].y + corner[0].h, 1080);
    const auto small = look_regions({{10, 10, 40, 10}}, 640, 320, 240, 8);
    EXPECT_EQ(small[0].w, 320);
    EXPECT_EQ(small[0].h, 240);
}

// One look at what fits the detector's input costs less than two and shows it no smaller.
TEST(LookRegions, JoinWhatFitsOneLook) {
    EXPECT_EQ(look_regions({{100, 100, 60, 100}, {400, 300, 60, 100}}, 640, 1920, 1080, 8).size(), 1u);
    EXPECT_EQ(look_regions({{100, 100, 60, 100}, {1500, 300, 60, 100}}, 640, 1920, 1080, 8).size(), 2u);
}

TEST(LookRegions, LoseNoMoverWhenThereAreTooMany) {
    std::vector<Region> movers;
    for (int i = 0; i < 9; ++i) movers.push_back({100 + 700 * (i % 5), 100 + 1000 * (i / 5), 50, 100});
    for (int most : {8, 3, 1}) {
        const auto looks = look_regions(movers, 640, 3840, 2160, most);
        EXPECT_EQ(static_cast<int>(looks.size()), most);
        for (const auto& m : movers)
            EXPECT_TRUE(std::any_of(looks.begin(), looks.end(), [&](const Region& r) {
                return m.x >= r.x && m.y >= r.y && m.x + m.w <= r.x + r.w && m.y + m.h <= r.y + r.h;
            })) << m.x << "," << m.y << " with " << most;
    }
    EXPECT_TRUE(look_regions({}, 640, 1920, 1080, 8).empty());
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

namespace {
// The tensor worked out one pixel at a time, straight from the definition.
std::vector<float> by_the_pixel(const Yuv420& p, Region r, int net) {
    const auto lb = zm::detect::compute_letterbox(r.w, r.h, net);
    const int w = std::min(net, static_cast<int>(std::round(static_cast<float>(r.w) * lb.scale)));
    const int h = std::min(net, static_cast<int>(std::round(static_cast<float>(r.h) * lb.scale)));
    const auto sample = [&](const uint8_t* plane, int stride, int i, int j, int sub) {
        const float k = sub == 1 ? 1.f : 0.5f;
        const int sw = r.w / sub, sh = r.h / sub;
        plane += (r.y / sub) * stride + r.x / sub;
        const float x = std::max(0.f, ((static_cast<float>(i) + 0.5f) / lb.scale - 0.5f) * k);
        const float y = std::max(0.f, ((static_cast<float>(j) + 0.5f) / lb.scale - 0.5f) * k);
        const int xa = std::min(static_cast<int>(x), sw - 1), xb = std::min(xa + 1, sw - 1);
        const int ya = std::min(static_cast<int>(y), sh - 1), yb = std::min(ya + 1, sh - 1);
        const float wx = x - static_cast<float>(xa), wy = y - static_cast<float>(ya);
        const auto across = [&](int row) {
            const float a = plane[row * stride + xa], b = plane[row * stride + xb];
            return a + (b - a) * wx;
        };
        return across(ya) + (across(yb) - across(ya)) * wy;
    };
    const auto unit = [](float v) { return std::min(std::max(v, 0.f), 255.f) / 255.f; };
    const size_t plane = static_cast<size_t>(net) * net;
    std::vector<float> out(3 * plane, 114.f / 255.f);
    for (int j = 0; j < h; ++j)
        for (int i = 0; i < w; ++i) {
            const float l = 1.164f * (sample(p.y, p.y_stride, i, j, 1) - 16.f);
            const float cb = sample(p.u, p.u_stride, i, j, 2) - 128.f, cr = sample(p.v, p.v_stride, i, j, 2) - 128.f;
            const size_t at = static_cast<size_t>(j + lb.pad_y) * net + lb.pad_x + i;
            out[at] = unit(l + 1.596f * cr);
            out[at + plane] = unit(l - 0.392f * cb - 0.813f * cr);
            out[at + 2 * plane] = unit(l + 2.017f * cb);
        }
    return out;
}
}  // namespace

TEST(CpuPicture, EveryPixelIsRightAtAnyScale) {
    Picture p(640, 360);
    uint32_t seed = 1;
    const auto noise = [&seed] { return static_cast<uint8_t>((seed = seed * 1664525u + 1013904223u) >> 24); };
    for (auto* plane : {&p.y, &p.u, &p.v})
        for (auto& b : *plane) b = noise();
    std::vector<float> chw(5, 7.f);   // one buffer for all, as the backend does: nothing may be left over
    struct Case { Region r; int net; };
    for (const Case& c : {Case{{0, 0, 640, 360}, 640},      // as it is
                          Case{{200, 100, 128, 96}, 640},   // stretched
                          Case{{100, 20, 90, 300}, 320},    // tall: padding at the sides
                          Case{{0, 0, 640, 360}, 224},      // shrunk: some rows are never used
                          Case{{638, 358, 2, 2}, 64}}) {    // the smallest region, in the corner
        ASSERT_TRUE(yuv420_to_chw(p.view(), c.r, c.net, chw).ok);
        const auto want = by_the_pixel(p.view(), c.r, c.net);
        ASSERT_EQ(chw.size(), want.size());
        float worst = 0;
        for (size_t i = 0; i < want.size(); ++i) worst = std::max(worst, std::fabs(chw[i] - want[i]));
        EXPECT_LT(worst, 1e-5f) << c.r.w << "x" << c.r.h << " to " << c.net;
    }
}
