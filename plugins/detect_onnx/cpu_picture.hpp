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

// A plane sampled at the output's columns. Rows of the output that are next to each
// other mostly need the same two rows of the plane, so the last two are kept.
class Plane {
public:
    Plane(const uint8_t* data, int stride, const Axis& ax, const Axis& ay, int count)
        : data_(data), stride_(stride), ax_(ax), ay_(ay), count_(count), kept_(static_cast<size_t>(count) * 2) {}

    void row(int j, float* out) {
        const float* top = across(ay_.a[j]);
        const float* bot = across(ay_.b[j]);   // the row below, so never the slot `top` is in
        const float wy = ay_.w[j];
        for (int i = 0; i < count_; ++i) out[i] = top[i] + (bot[i] - top[i]) * wy;
    }

private:
    const float* across(int k) {
        float* to = kept_.data() + static_cast<size_t>(k & 1) * count_;
        if (which_[k & 1] == k) return to;
        which_[k & 1] = k;
        const uint8_t* from = data_ + static_cast<size_t>(k) * stride_;
        for (int i = 0; i < count_; ++i) {
            const int a = from[ax_.a[i]], b = from[ax_.b[i]];
            to[i] = static_cast<float>(a) + static_cast<float>(b - a) * ax_.w[i];
        }
        return to;
    }

    const uint8_t* data_;
    int stride_;
    const Axis &ax_, &ay_;
    int count_;
    std::vector<float> kept_;
    int which_[2] = {-1, -1};
};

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
    Plane luma(yp, p.y_stride, lx, ly, w), blue(up, p.u_stride, cx, cy, w), red(vp, p.v_stride, cx, cy, w);
    std::vector<float> rows(static_cast<size_t>(w) * 3);
    float *Y = rows.data(), *U = Y + w, *V = U + w;
    for (int j = 0; j < h; ++j) {
        luma.row(j, Y);
        blue.row(j, U);
        red.row(j, V);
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
