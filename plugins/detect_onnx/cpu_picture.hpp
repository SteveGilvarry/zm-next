#pragma once
// cpu_picture.hpp - a decoded YUV 4:2:0 picture, or a region of it, as the model's
// input tensor. The same letterbox and BT.601 conversion as the CUDA kernel
// (detect_cuda.cu), but it also honours full-range video, which many cameras send
// on their sub stream. tests/test_cpu_picture.cpp.

#include "hw_backend.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace zm::hw {

struct Yuv420 {
    const uint8_t *y, *u, *v;
    int y_stride, u_stride, v_stride;
    int width, height;
    bool full_range;   // luma 0..255 instead of 16..235
};

struct PictureTensor {
    bool ok = false;
    zm::detect::Letterbox lb;
    int org_x = 0, org_y = 0;   // the region's corner as used, rounded to even
};

namespace cpu_picture_detail {

// For each output pixel, the two samples either side and the weight of the second.
struct Axis {
    std::vector<int> a, b;
    std::vector<float> w;
    void build(int count, float scale, float sample_scale, int samples) {
        a.resize(static_cast<size_t>(count));
        b.resize(static_cast<size_t>(count));
        w.resize(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i) {
            const float s = std::max(0.f, ((static_cast<float>(i) + 0.5f) / scale - 0.5f) * sample_scale);
            const int k = std::min(static_cast<int>(s), samples - 1);
            a[i] = k;
            b[i] = std::min(k + 1, samples - 1);
            w[i] = s - static_cast<float>(k);
        }
    }
};

inline void sample_row(const uint8_t* plane, int stride, const Axis& ax, const Axis& ay, int row, float* out, int count) {
    const uint8_t* top = plane + static_cast<size_t>(ay.a[row]) * stride;
    const uint8_t* bot = plane + static_cast<size_t>(ay.b[row]) * stride;
    const float wy = ay.w[row];
    for (int i = 0; i < count; ++i) {
        const int a = ax.a[i], b = ax.b[i];
        const float wx = ax.w[i];
        const float t = static_cast<float>(top[a]) + static_cast<float>(top[b] - top[a]) * wx;
        const float u = static_cast<float>(bot[a]) + static_cast<float>(bot[b] - bot[a]) * wx;
        out[i] = t + (u - t) * wy;
    }
}

}  // namespace cpu_picture_detail

// Fills `out` with 3*net*net floats (red, green, blue planes, 0..1, grey padding).
// `crop` {} is the whole picture. Not ok when the region lies outside it.
inline PictureTensor yuv420_to_chw(const Yuv420& p, Region crop, int net, std::vector<float>& out) {
    using namespace cpu_picture_detail;
    PictureTensor t;
    if (crop.w <= 0 || crop.h <= 0) crop = {0, 0, p.width, p.height};
    crop.x = std::max(0, crop.x) & ~1;
    crop.y = std::max(0, crop.y) & ~1;
    crop.w = std::min(crop.w, p.width - crop.x) & ~1;
    crop.h = std::min(crop.h, p.height - crop.y) & ~1;
    if (crop.w <= 0 || crop.h <= 0 || net <= 0) return t;

    t.lb = zm::detect::compute_letterbox(crop.w, crop.h, net);
    t.org_x = crop.x;
    t.org_y = crop.y;
    const int w = std::min(net, static_cast<int>(std::round(static_cast<float>(crop.w) * t.lb.scale)));
    const int h = std::min(net, static_cast<int>(std::round(static_cast<float>(crop.h) * t.lb.scale)));
    const size_t plane = static_cast<size_t>(net) * net;
    out.assign(3 * plane, 114.0f / 255.0f);

    Axis lx, ly, cx, cy;
    lx.build(w, t.lb.scale, 1.f, crop.w);
    ly.build(h, t.lb.scale, 1.f, crop.h);
    cx.build(w, t.lb.scale, 0.5f, crop.w / 2);
    cy.build(h, t.lb.scale, 0.5f, crop.h / 2);
    const uint8_t* yp = p.y + static_cast<size_t>(crop.y) * p.y_stride + crop.x;
    const uint8_t* up = p.u + static_cast<size_t>(crop.y / 2) * p.u_stride + crop.x / 2;
    const uint8_t* vp = p.v + static_cast<size_t>(crop.y / 2) * p.v_stride + crop.x / 2;

    const float base = p.full_range ? 0.f : 16.f, ky = p.full_range ? 1.f : 1.164f;
    const float rv = p.full_range ? 1.402f : 1.596f, gu = p.full_range ? 0.344f : 0.392f;
    const float gv = p.full_range ? 0.714f : 0.813f, bu = p.full_range ? 1.772f : 2.017f;
    const auto unit = [](float x) { return std::min(std::max(x, 0.f), 255.f) * (1.f / 255.f); };
    std::vector<float> rows(static_cast<size_t>(w) * 3);
    float *Y = rows.data(), *U = Y + w, *V = U + w;
    for (int j = 0; j < h; ++j) {
        sample_row(yp, p.y_stride, lx, ly, j, Y, w);
        sample_row(up, p.u_stride, cx, cy, j, U, w);
        sample_row(vp, p.v_stride, cx, cy, j, V, w);
        float* r = out.data() + static_cast<size_t>(j + t.lb.pad_y) * net + t.lb.pad_x;
        float *g = r + plane, *b = g + plane;
        for (int i = 0; i < w; ++i) {
            const float l = ky * (Y[i] - base), cb = U[i] - 128.f, cr = V[i] - 128.f;
            r[i] = unit(l + rv * cr);
            g[i] = unit(l - gu * cb - gv * cr);
            b[i] = unit(l + bu * cb);
        }
    }
    t.ok = true;
    return t;
}

}  // namespace zm::hw
