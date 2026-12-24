// Cropping and resizing frames for the models.
#include "../image_ops.hpp"

#include <gtest/gtest.h>

using namespace zm::lpr;

namespace {
struct Frame {
    int w, h;
    bool yuv;
    std::vector<uint8_t> px;
    FrameView view() const { return {px.data(), w, h, yuv}; }
};

Frame rgb(int w, int h, uint8_t (*at)(int x, int y, int c)) {
    Frame f{w, h, false, std::vector<uint8_t>(w * h * 3)};
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int c = 0; c < 3; ++c) f.px[(y * w + x) * 3 + c] = at(x, y, c);
    return f;
}

// BT.601 limited range, chroma averaged over 2x2.
Frame to_yuv(const Frame& in) {
    const int w = in.w, h = in.h, cw = (w + 1) / 2, ch = (h + 1) / 2;
    Frame f{w, h, true, std::vector<uint8_t>(w * h + 2 * cw * ch)};
    const auto px = [&](int x, int y, int c) {
        return static_cast<double>(in.px[(std::min(y, h - 1) * w + std::min(x, w - 1)) * 3 + c]);
    };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            f.px[y * w + x] = static_cast<uint8_t>(16.5 + (65.738 * px(x, y, 0) + 129.057 * px(x, y, 1) + 25.064 * px(x, y, 2)) / 256);
    for (int y = 0; y < ch; ++y)
        for (int x = 0; x < cw; ++x) {
            double c[3] = {};
            for (int i = 0; i < 3; ++i)
                for (int k = 0; k < 4; ++k) c[i] += px(2 * x + k % 2, 2 * y + k / 2, i) / 4;
            f.px[w * h + y * cw + x] = static_cast<uint8_t>(128.5 + (-37.945 * c[0] - 74.494 * c[1] + 112.439 * c[2]) / 256);
            f.px[w * h + cw * ch + y * cw + x] = static_cast<uint8_t>(128.5 + (112.439 * c[0] - 94.154 * c[1] - 18.285 * c[2]) / 256);
        }
    return f;
}

uint8_t gradient(int x, int y, int c) { return static_cast<uint8_t>(40 + (c == 0 ? x : c == 1 ? y : (x + y) / 2)); }
uint8_t red(int, int, int c) { return c == 0 ? 255 : 0; }
}  // namespace

TEST(ImageOps, CropsYuvColour) {
    const auto f = to_yuv(rgb(64, 64, red));
    const auto c = crop_rgb(f.view(), {10, 10, 20, 20}, 0);
    ASSERT_EQ(c.w, 20);
    ASSERT_EQ(c.h, 20);
    EXPECT_NEAR(c.px[0], 255, 6);
    EXPECT_NEAR(c.px[1], 0, 6);
    EXPECT_NEAR(c.px[2], 0, 6);
}

TEST(ImageOps, YuvAndRgbCropsAgree) {
    for (const int size : {128, 127}) {   // odd frame sizes have an extra chroma column and row
        const auto a = rgb(size, size, gradient);
        const auto b = to_yuv(a);
        for (const Box box : {Box{20, 20, 40, 30}, Box{21, 33, 41, 29}, Box{90, 90, 60, 60}}) {
            const auto p = crop_rgb(a.view(), box, .1f), q = crop_rgb(b.view(), box, .1f);
            ASSERT_EQ(p.w, q.w);
            ASSERT_EQ(p.h, q.h);
            for (size_t i = 0; i < p.px.size(); ++i) ASSERT_NEAR(p.px[i], q.px[i], 6) << i;
        }
    }
}

TEST(ImageOps, CropPadsByWidth) {
    const auto f = rgb(200, 200, gradient);
    const auto c = crop_rgb(f.view(), {50, 60, 100, 40}, .1f);
    EXPECT_EQ(c.w, 120);
    EXPECT_EQ(c.h, 60);
    EXPECT_EQ(c.x, 40);
    EXPECT_EQ(c.y, 50);
    EXPECT_EQ(c.px[0], gradient(40, 50, 0));
}

TEST(ImageOps, ClampsAtEdges) {
    const auto f = rgb(100, 80, gradient);
    for (const Box box : {Box{-10, 10, 30, 30}, Box{85, 10, 30, 30}, Box{10, -10, 30, 30}, Box{10, 65, 30, 30}}) {
        const auto c = crop_rgb(f.view(), box, 0);
        EXPECT_GT(c.w * c.h, 0);
        EXPECT_LT(c.w * c.h, 900);
        EXPECT_EQ(c.px.size(), static_cast<size_t>(c.w * c.h * 3));
    }
    for (const Box box : {Box{200, 10, 30, 30}, Box{-50, 10, 30, 30}, Box{10, 10, 0, 0}, Box{10, 10, NAN, 5}})
        EXPECT_EQ(crop_rgb(f.view(), box, 0).w, 0);
}

TEST(ImageOps, LetterboxMapsBack) {
    // One white pixel block; where it lands must map back to where it was.
    for (const auto& [w, h] : {std::pair{300, 100}, std::pair{40, 60}}) {
        RgbImage img;
        img.w = w;
        img.h = h;
        img.px.assign(w * h * 3, 0);
        const int bx = w * 3 / 4, by = h / 4;
        for (int y = by - 3; y <= by + 3; ++y)
            for (int x = bx - 3; x <= bx + 3; ++x)
                for (int c = 0; c < 3; ++c) img.px[(y * w + x) * 3 + c] = 255;
        std::vector<float> out(3 * 128 * 128);
        const Fit fit = letterbox_chw(img, 128, out.data());
        double sx = 0, sy = 0, n = 0;
        for (int y = 0; y < 128; ++y)
            for (int x = 0; x < 128; ++x) {
                const bool inside = x >= fit.dx && y >= fit.dy && x < 128 - fit.dx - 1 && y < 128 - fit.dy - 1;
                if (!inside) continue;
                const double v = out[y * 128 + x];
                sx += v * (x + .5);
                sy += v * (y + .5);
                n += v;
            }
        ASSERT_GT(n, 0);
        EXPECT_NEAR((sx / n - fit.dx) / fit.scale, bx + .5, 1);
        EXPECT_NEAR((sy / n - fit.dy) / fit.scale, by + .5, 1);
        EXPECT_NEAR(out[0], 114 / 255.f, .01);   // the corner is padding
    }
}

TEST(ImageOps, LetterboxAveragesWhenShrinking) {
    RgbImage img;   // one-pixel stripes: sampling would give all black or all white
    img.w = img.h = 512;
    img.px.resize(512 * 512 * 3);
    for (size_t i = 0; i < img.px.size(); ++i) img.px[i] = (i / 3) % 2 ? 255 : 0;
    std::vector<float> out(3 * 128 * 128);
    letterbox_chw(img, 128, out.data());
    for (float v : out) ASSERT_NEAR(v, .5, .01);
}

TEST(ImageOps, ResizeIdentity) {
    const auto f = rgb(37, 21, gradient);
    const auto img = crop_rgb(f.view(), {0, 0, 37, 21}, 0);
    std::vector<uint8_t> out(37 * 21 * 3);
    resize_hwc(img, 37, 21, out.data());
    EXPECT_EQ(out, img.px);
}

TEST(ImageOps, Overexposed) {
    EXPECT_TRUE(overexposed(crop_rgb(rgb(60, 20, [](int, int, int) { return uint8_t{255}; }).view(), {0, 0, 60, 20}, 0)));
    // Dark letters on white: 40% ink.
    EXPECT_FALSE(overexposed(crop_rgb(
        rgb(60, 20, [](int x, int, int) { return static_cast<uint8_t>(x % 5 < 2 ? 20 : 235); }).view(), {0, 0, 60, 20}, 0)));
    EXPECT_FALSE(overexposed({}));
}
