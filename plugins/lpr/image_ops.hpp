#pragma once

// Cutting vehicles and plates out of a decoded frame and resizing them for the
// models. Only the part that is needed is converted to RGB.

#include "geometry.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace zm::lpr {

// Tightly packed yuv420p (Y, U, V planes, chroma rounded up), or rgb24.
struct FrameView {
    const uint8_t* data = nullptr;
    int w = 0, h = 0;
    bool yuv420p = false;
};

struct RgbImage {
    int w = 0, h = 0;
    std::vector<uint8_t> px;   // w*h*3
    int x = 0, y = 0;          // where it was cut from
};

// `pad` widens the box on every side by that share of its width. Clamped to the
// frame; w == 0 when nothing is left.
inline RgbImage crop_rgb(const FrameView& f, const Box& box, float pad) {
    RgbImage out;
    const float p = pad * box.w;
    const float x0 = std::max(0.f, box.x - p), y0 = std::max(0.f, box.y - p);
    const float x1 = std::min(static_cast<float>(f.w), box.x + box.w + p);
    const float y1 = std::min(static_cast<float>(f.h), box.y + box.h + p);
    if (!f.data || !(box.w > 0) || !(box.h > 0) || !(x1 - x0 >= 1) || !(y1 - y0 >= 1)) return out;
    out.x = static_cast<int>(x0);
    out.y = static_cast<int>(y0);
    out.w = static_cast<int>(std::ceil(x1)) - out.x;
    out.h = static_cast<int>(std::ceil(y1)) - out.y;
    out.px.resize(static_cast<size_t>(out.w) * out.h * 3);

    uint8_t* dst = out.px.data();
    if (!f.yuv420p) {
        for (int y = 0; y < out.h; ++y, dst += out.w * 3) {
            const uint8_t* src = f.data + (static_cast<size_t>(out.y + y) * f.w + out.x) * 3;
            std::copy(src, src + out.w * 3, dst);
        }
        return out;
    }
    const int cw = (f.w + 1) / 2, ch = (f.h + 1) / 2;
    const uint8_t* u_plane = f.data + static_cast<size_t>(f.w) * f.h;
    const uint8_t* v_plane = u_plane + static_cast<size_t>(cw) * ch;
    const auto byte = [](int v) { return static_cast<uint8_t>(std::clamp((v + 128) >> 8, 0, 255)); };
    for (int y = out.y; y < out.y + out.h; ++y) {
        const uint8_t* luma = f.data + static_cast<size_t>(y) * f.w;
        const uint8_t* us = u_plane + static_cast<size_t>(y / 2) * cw;
        const uint8_t* vs = v_plane + static_cast<size_t>(y / 2) * cw;
        for (int x = out.x; x < out.x + out.w; ++x) {   // BT.601, limited range
            const int c = 298 * (luma[x] - 16), d = us[x / 2] - 128, e = vs[x / 2] - 128;
            *dst++ = byte(c + 409 * e);
            *dst++ = byte(c - 100 * d - 208 * e);
            *dst++ = byte(c + 516 * d);
        }
    }
    return out;
}

// Bilinear with half-pixel centres.
inline void resize_hwc(const RgbImage& in, int w, int h, uint8_t* dst) {
    for (int y = 0; y < h; ++y) {
        const float fy = std::clamp((y + .5f) * in.h / h - .5f, 0.f, in.h - 1.f);
        const int y0 = static_cast<int>(fy), y1 = std::min(y0 + 1, in.h - 1);
        const float wy = fy - y0;
        for (int x = 0; x < w; ++x) {
            const float fx = std::clamp((x + .5f) * in.w / w - .5f, 0.f, in.w - 1.f);
            const int x0 = static_cast<int>(fx), x1 = std::min(x0 + 1, in.w - 1);
            const float wx = fx - x0;
            for (int c = 0; c < 3; ++c) {
                const auto at = [&](int yy, int xx) { return static_cast<float>(in.px[(static_cast<size_t>(yy) * in.w + xx) * 3 + c]); };
                const float top = at(y0, x0) * (1 - wx) + at(y0, x1) * wx;
                const float bottom = at(y1, x0) * (1 - wx) + at(y1, x1) * wx;
                *dst++ = static_cast<uint8_t>(top * (1 - wy) + bottom * wy + .5f);
            }
        }
    }
}

// Average of the source pixels under each output pixel, for shrinking.
inline void shrink_hwc(const RgbImage& in, int w, int h, uint8_t* dst) {
    struct Span { int from; std::vector<float> weight; };
    const auto spans = [](int in_size, int out_size) {
        std::vector<Span> out(out_size);
        const double scale = static_cast<double>(in_size) / out_size;
        for (int i = 0; i < out_size; ++i) {
            const double a = i * scale, b = std::min<double>(a + scale, in_size);
            out[i].from = static_cast<int>(a);
            for (int p = out[i].from; p < b; ++p)
                out[i].weight.push_back(static_cast<float>((std::min<double>(p + 1, b) - std::max<double>(p, a)) / (b - a)));
        }
        return out;
    };
    const auto xs = spans(in.w, w), ys = spans(in.h, h);
    std::vector<float> row(static_cast<size_t>(w) * 3);
    for (const auto& ry : ys) {
        std::fill(row.begin(), row.end(), .5f);
        for (size_t j = 0; j < ry.weight.size(); ++j) {
            const uint8_t* src = in.px.data() + static_cast<size_t>(ry.from + static_cast<int>(j)) * in.w * 3;
            float* acc = row.data();
            for (const auto& rx : xs) {
                float sum[3] = {};
                const uint8_t* p = src + rx.from * 3;
                for (const float wt : rx.weight)
                    for (float& s : sum) s += wt * *p++;
                for (const float s : sum) *acc++ += ry.weight[j] * s;
            }
        }
        for (const float v : row) *dst++ = static_cast<uint8_t>(std::min(v, 255.f));
    }
}

struct Fit { float scale = 1; int dx = 0, dy = 0; };   // out = in * scale + d

// Fit into a net x net square on grey, planar RGB, 0-1.
inline Fit letterbox_chw(const RgbImage& in, int net, float* dst) {
    Fit fit;
    fit.scale = std::min(static_cast<float>(net) / in.w, static_cast<float>(net) / in.h);
    const int w = std::clamp(static_cast<int>(std::lround(in.w * fit.scale)), 1, net);
    const int h = std::clamp(static_cast<int>(std::lround(in.h * fit.scale)), 1, net);
    fit.dx = (net - w) / 2;
    fit.dy = (net - h) / 2;
    std::vector<uint8_t> small(static_cast<size_t>(w) * h * 3);
    if (fit.scale < 1) shrink_hwc(in, w, h, small.data());
    else resize_hwc(in, w, h, small.data());

    const size_t plane = static_cast<size_t>(net) * net;
    std::fill(dst, dst + 3 * plane, 114 / 255.f);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int c = 0; c < 3; ++c)
                dst[c * plane + static_cast<size_t>(y + fit.dy) * net + x + fit.dx] =
                    small[(static_cast<size_t>(y) * w + x) * 3 + c] / 255.f;
    return fit;
}

// Mostly burnt-out white: no reader can help, the camera has to change.
inline bool overexposed(const RgbImage& in) {
    size_t white = 0;
    for (size_t i = 0; i + 2 < in.px.size(); i += 3)
        white += (77 * in.px[i] + 150 * in.px[i + 1] + 29 * in.px[i + 2]) >> 8 >= 250;
    return white * 2 > in.px.size() / 3;
}

}  // namespace zm::lpr
