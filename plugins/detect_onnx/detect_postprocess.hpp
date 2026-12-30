#pragma once

// Pure, runtime-free pre/post-processing for the ONNX detector. Kept separate
// from the ONNX Runtime session so it can be unit-tested without a model.

#include <cstdint>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>

namespace zm::detect {

// The model a detector is asked to run. `format` says how to read it
// (model_formats() in detect_model.hpp); empty or "auto" works it out from the file.
struct ModelRef {
    std::string path;
    int net = 640;   // width and height of the picture it takes
    std::string format;

    bool operator==(const ModelRef& o) const { return std::tie(path, net, format) == std::tie(o.path, o.net, o.format); }
    bool operator<(const ModelRef& o) const { return std::tie(path, net, format) < std::tie(o.path, o.net, o.format); }
};

// Letterbox mapping: how a (src_w x src_h) image is scaled + padded into a
// square `net`x`net` network input while preserving aspect ratio.
struct Letterbox {
    int   net   = 640;
    int   src_w = 0;
    int   src_h = 0;
    float scale = 1.0f;  // applied to source pixels to get net-space pixels
    int   pad_x = 0;     // left padding in net space
    int   pad_y = 0;     // top padding in net space
};

inline Letterbox compute_letterbox(int src_w, int src_h, int net) {
    Letterbox lb;
    lb.net = net;
    lb.src_w = src_w;
    lb.src_h = src_h;
    lb.scale = std::min(static_cast<float>(net) / static_cast<float>(src_w),
                        static_cast<float>(net) / static_cast<float>(src_h));
    const int new_w = static_cast<int>(std::round(src_w * lb.scale));
    const int new_h = static_cast<int>(std::round(src_h * lb.scale));
    lb.pad_x = (net - new_w) / 2;
    lb.pad_y = (net - new_h) / 2;
    return lb;
}

// Bilinear letterbox of an interleaved RGB24 source into a planar, normalized
// CHW float buffer (3*net*net), padding value 114/255 (YOLO convention).
// `dst` must hold 3*net*net floats.
inline void letterbox_rgb_to_chw(const uint8_t* rgb, const Letterbox& lb, float* dst) {
    const int net = lb.net;
    const float pad = 114.0f / 255.0f;
    const int plane = net * net;
    for (int i = 0; i < 3 * plane; ++i) dst[i] = pad;

    const int new_w = static_cast<int>(std::round(lb.src_w * lb.scale));
    const int new_h = static_cast<int>(std::round(lb.src_h * lb.scale));
    if (new_w <= 0 || new_h <= 0) return;

    for (int y = 0; y < new_h; ++y) {
        // Map dst row -> source row (bilinear).
        const float sy = (y + 0.5f) / lb.scale - 0.5f;
        const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, lb.src_h - 1);
        const int y1 = std::min(y0 + 1, lb.src_h - 1);
        const float wy = sy - std::floor(sy);
        const int dy = y + lb.pad_y;
        for (int x = 0; x < new_w; ++x) {
            const float sx = (x + 0.5f) / lb.scale - 0.5f;
            const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, lb.src_w - 1);
            const int x1 = std::min(x0 + 1, lb.src_w - 1);
            const float wx = sx - std::floor(sx);
            const int dx = x + lb.pad_x;
            for (int c = 0; c < 3; ++c) {
                const float p00 = rgb[(y0 * lb.src_w + x0) * 3 + c];
                const float p01 = rgb[(y0 * lb.src_w + x1) * 3 + c];
                const float p10 = rgb[(y1 * lb.src_w + x0) * 3 + c];
                const float p11 = rgb[(y1 * lb.src_w + x1) * 3 + c];
                const float top = p00 + (p01 - p00) * wx;
                const float bot = p10 + (p11 - p10) * wx;
                dst[c * plane + dy * net + dx] = (top + (bot - top) * wy) / 255.0f;
            }
        }
    }
}

// A detection in source-image pixel coordinates (x,y = top-left; w,h = size).
struct Box {
    float x = 0, y = 0, w = 0, h = 0;
    float confidence = 0;
    int   class_id = -1;
};

// Map a net-space xyxy box back to source-image pixels via the letterbox.
inline Box unletterbox_xyxy(float x1, float y1, float x2, float y2, const Letterbox& lb) {
    Box b;
    const float sx1 = (x1 - lb.pad_x) / lb.scale;
    const float sy1 = (y1 - lb.pad_y) / lb.scale;
    const float sx2 = (x2 - lb.pad_x) / lb.scale;
    const float sy2 = (y2 - lb.pad_y) / lb.scale;
    b.x = std::clamp(sx1, 0.0f, static_cast<float>(lb.src_w));
    b.y = std::clamp(sy1, 0.0f, static_cast<float>(lb.src_h));
    b.w = std::clamp(sx2, 0.0f, static_cast<float>(lb.src_w)) - b.x;
    b.h = std::clamp(sy2, 0.0f, static_cast<float>(lb.src_h)) - b.y;
    return b;
}

// Add a net-space xyxy box to `boxes`, unless its class is filtered out or it has no area.
inline void add_box(std::vector<Box>& boxes, float x1, float y1, float x2, float y2, float conf, int cls,
                    const Letterbox& lb, const std::vector<int>& allow) {
    if (!allow.empty() && std::find(allow.begin(), allow.end(), cls) == allow.end()) return;
    Box b = unletterbox_xyxy(x1, y1, x2, y2, lb);
    if (!(b.w > 0) || !(b.h > 0)) return;
    b.confidence = conf;
    b.class_id = cls;
    boxes.push_back(b);
}

// Decode a YOLO26-style NMS-free output tensor [num x 6] = (x1,y1,x2,y2,conf,
// class_id), already de-duplicated, into source-pixel boxes. Only a confidence
// threshold (and optional class allow-list) is applied.
inline std::vector<Box> decode_nms_free(const float* out, int num, const Letterbox& lb,
                                        float conf_thr,
                                        const std::vector<int>& allow = {}) {
    std::vector<Box> boxes;
    for (int i = 0; i < num; ++i) {
        const float* r = out + i * 6;
        if (!(r[4] >= conf_thr)) continue;
        add_box(boxes, r[0], r[1], r[2], r[3], r[4], static_cast<int>(std::lround(r[5])), lb, allow);
    }
    return boxes;
}

// Decode D-FINE's three outputs (also RT-DETR's and DEIM's): labels [num], scores [num]
// and net-space xyxy boxes [num x 4]. No duplicates to remove.
inline std::vector<Box> decode_labelled(const int64_t* labels, const float* xyxy, const float* scores, int num,
                                        const Letterbox& lb, float conf_thr, const std::vector<int>& allow = {}) {
    std::vector<Box> boxes;
    for (int i = 0; i < num; ++i) {
        if (!(scores[i] >= conf_thr)) continue;
        const float* r = xyxy + i * 4;
        add_box(boxes, r[0], r[1], r[2], r[3], scores[i], static_cast<int>(labels[i]), lb, allow);
    }
    return boxes;
}

// Decode RF-DETR's raw outputs: boxes [queries x 4] as centre and size in 0..1, and
// logits [queries x slots]. `class_of` gives each slot's class id, -1 for a slot that
// is no class. Like RF-DETR itself, a query may yield several classes, and at most
// `queries` boxes come back.
inline std::vector<Box> decode_logits(const float* cxcywh, const float* logits, int queries, int slots,
                                      const std::vector<int>& class_of, const Letterbox& lb, float conf_thr,
                                      const std::vector<int>& allow = {}) {
    // Compare logits, so that only the few hits need the exponential.
    const float inf = std::numeric_limits<float>::infinity();
    const float least = conf_thr <= 0 ? -inf : conf_thr >= 1 ? inf : std::log(conf_thr / (1 - conf_thr));
    struct Hit { float logit; int query, slot; };
    std::vector<Hit> hits;
    for (int q = 0; q < queries; ++q)
        for (int s = 0; s < slots; ++s)
            if (class_of[s] >= 0 && logits[q * slots + s] >= least) hits.push_back({logits[q * slots + s], q, s});
    if (hits.size() > static_cast<size_t>(queries)) {
        std::nth_element(hits.begin(), hits.begin() + queries, hits.end(),
                         [](const Hit& a, const Hit& b) { return a.logit > b.logit; });
        hits.resize(queries);
    }
    std::vector<Box> boxes;
    const float net = static_cast<float>(lb.net);
    for (const Hit& h : hits) {
        const float* r = cxcywh + h.query * 4;
        add_box(boxes, (r[0] - r[2] / 2) * net, (r[1] - r[3] / 2) * net, (r[0] + r[2] / 2) * net,
                (r[1] + r[3] / 2) * net, 1 / (1 + std::exp(-h.logit)), class_of[h.slot], lb, allow);
    }
    return boxes;
}

// Greedy IoU de-duplication (keep highest-confidence box per cluster, same class).
// Used to merge detections from overlapping ROI crops and the full-frame sweep.
inline std::vector<Box> merge_overlapping(std::vector<Box> boxes, float iou_thr = 0.5f) {
    std::sort(boxes.begin(), boxes.end(),
              [](const Box& a, const Box& b) { return a.confidence > b.confidence; });
    std::vector<Box> keep;
    for (const auto& b : boxes) {
        bool dup = false;
        for (const auto& k : keep) {
            if (k.class_id != b.class_id) continue;
            const float ix = std::max(0.f, std::min(b.x + b.w, k.x + k.w) - std::max(b.x, k.x));
            const float iy = std::max(0.f, std::min(b.y + b.h, k.y + k.h) - std::max(b.y, k.y));
            const float inter = ix * iy, uni = b.w * b.h + k.w * k.h - inter;
            if (uni > 0 && inter / uni > iou_thr) { dup = true; break; }
        }
        if (!dup) keep.push_back(b);
    }
    return keep;
}

// How many predictions a detector makes with one per cell of the 8, 16 and 32 pixel grids.
inline int64_t grid_cells(int net) {
    int64_t n = 0;
    for (const int stride : {8, 16, 32}) n += static_cast<int64_t>(net / stride) * (net / stride);
    return n;
}

// Decode YOLOX's output [cells x columns] = (cx, cy, w, h, objectness, a score per
// class) and remove duplicates. The usual export leaves the boxes relative to their
// grid cell; one made with --decode_in_inference has them in net-space pixels, which
// shows in the average centre: the middle of the picture instead of about half a cell.
inline std::vector<Box> decode_grid(const float* out, int net, int columns, const Letterbox& lb, float conf_thr,
                                    const std::vector<int>& allow = {}, float iou_thr = 0.65f) {
    const int64_t cells = grid_cells(net);
    double centre = 0;
    for (int64_t i = 0; i < cells; ++i) centre += out[i * columns];
    const bool in_pixels = centre / static_cast<double>(cells) > net / 8.0;

    std::vector<Box> boxes;
    const float* r = out;
    for (const int stride : {8, 16, 32}) {
        for (int gy = 0; gy < net / stride; ++gy) {
            for (int gx = 0; gx < net / stride; ++gx, r += columns) {
                if (!(r[4] >= conf_thr)) continue;   // the class score is at most 1
                const float* best = std::max_element(r + 5, r + columns);
                const float conf = r[4] * *best;
                if (!(conf >= conf_thr)) continue;
                float cx = r[0], cy = r[1], w = r[2], h = r[3];
                if (!in_pixels) {
                    cx = (cx + static_cast<float>(gx)) * static_cast<float>(stride);
                    cy = (cy + static_cast<float>(gy)) * static_cast<float>(stride);
                    w = std::exp(w) * static_cast<float>(stride);
                    h = std::exp(h) * static_cast<float>(stride);
                }
                add_box(boxes, cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2, conf,
                        static_cast<int>(best - (r + 5)), lb, allow);
            }
        }
    }
    return merge_overlapping(std::move(boxes), iou_thr);
}

// Part of a picture that the model looks at on its own.
struct Tile {
    int x = 0, y = 0, w = 0, h = 0;
};

// The whole picture and, for n > 1, n by n parts of it. Each part is a quarter
// larger than its share, so a person on a seam fits in one of them. Shrinking a
// 4K picture to the model's input leaves distant people too small to find.
inline std::vector<Tile> tiles_of(int w, int h, int n) {
    std::vector<Tile> tiles{{0, 0, w, h}};
    if (n < 2) return tiles;
    const int tw = std::min(w, w * 5 / (4 * n)), th = std::min(h, h * 5 / (4 * n));
    for (int row = 0; row < n; ++row)
        for (int col = 0; col < n; ++col)
            tiles.push_back({(w - tw) * col / (n - 1), (h - th) * row / (n - 1), tw, th});
    return tiles;
}

// What one tile showed, in whole-picture pixels.
struct TileBoxes {
    Tile tile;
    std::vector<Box> boxes;
};

// The boxes of a w x h picture from looks at several tiles of it. Looks of two
// tiles at one thing become one box that holds both. A box that a seam cuts
// joins the box that holds nearly all of it.
inline std::vector<Box> join_tiles(const std::vector<TileBoxes>& looks, int w, int h) {
    struct Entry { Box box; size_t tile; bool cut; };
    std::vector<Entry> all;
    for (size_t i = 0; i < looks.size(); ++i) {
        const Tile& t = looks[i].tile;
        const float edge = 2.0f;
        for (const auto& b : looks[i].boxes)
            all.push_back({b, i, (t.x > 0 && b.x <= t.x + edge) || (t.y > 0 && b.y <= t.y + edge) ||
                                 (t.x + t.w < w && b.x + b.w >= t.x + t.w - edge) ||
                                 (t.y + t.h < h && b.y + b.h >= t.y + t.h - edge)});
    }
    std::stable_sort(all.begin(), all.end(), [](const Entry& a, const Entry& b) { return !a.cut && b.cut; });
    std::vector<Entry> kept;
    for (const auto& e : all) {
        const Box& b = e.box;
        Entry* same = nullptr;
        float best = 0.5f;
        for (auto& k : kept) {
            if (k.box.class_id != b.class_id || k.tile == e.tile) continue;
            const float ix = std::max(0.f, std::min(b.x + b.w, k.box.x + k.box.w) - std::max(b.x, k.box.x));
            const float iy = std::max(0.f, std::min(b.y + b.h, k.box.y + k.box.h) - std::max(b.y, k.box.y));
            const float inter = ix * iy, uni = b.w * b.h + k.box.w * k.box.h - inter;
            float share = uni > 0 ? inter / uni : 0;
            if (e.cut && inter > 0.8f * b.w * b.h) share = std::max(share, 0.51f);
            if (share > best) { best = share; same = &k; }
        }
        if (!same) { kept.push_back(e); continue; }
        Box& k = same->box;
        const float x1 = std::max(b.x + b.w, k.x + k.w), y1 = std::max(b.y + b.h, k.y + k.h);
        k.x = std::min(b.x, k.x);
        k.y = std::min(b.y, k.y);
        k.w = x1 - k.x;
        k.h = y1 - k.y;
        k.confidence = std::max(b.confidence, k.confidence);
    }
    std::vector<Box> boxes;
    for (const auto& k : kept) boxes.push_back(k.box);
    return boxes;
}

// Look at a w x h RGB24 picture and, for n > 1, at n by n parts of it. `infer` runs
// the model on one letterboxed look (3*net*net floats in 0..1) and gives the boxes in
// that look's own pixels, or nothing if it failed. `complete` is false if any look did.
struct TiledBoxes {
    std::vector<Box> boxes;
    bool complete = true;
};
template <class Infer>
TiledBoxes detect_tiled(const uint8_t* rgb, int w, int h, int n, int net, std::vector<uint8_t>& part, std::vector<float>& chw,
                        Infer&& infer) {
    TiledBoxes out;
    std::vector<TileBoxes> looks;
    chw.resize(static_cast<size_t>(3) * net * net);
    for (const Tile& t : tiles_of(w, h, n)) {
        const uint8_t* px = rgb;
        if (t.w != w || t.h != h) {
            const size_t row = static_cast<size_t>(t.w) * 3;
            part.resize(row * t.h);
            for (int y = 0; y < t.h; ++y) {
                const uint8_t* from = rgb + (static_cast<size_t>(t.y + y) * w + t.x) * 3;
                std::copy(from, from + row, part.data() + row * y);
            }
            px = part.data();
        }
        const Letterbox lb = compute_letterbox(t.w, t.h, net);
        letterbox_rgb_to_chw(px, lb, chw.data());
        std::optional<std::vector<Box>> found = infer(static_cast<const float*>(chw.data()), lb);
        if (!found) {
            out.complete = false;
            continue;
        }
        for (Box& b : *found) {
            b.x += static_cast<float>(t.x);
            b.y += static_cast<float>(t.y);
        }
        looks.push_back({t, std::move(*found)});
    }
    out.boxes = join_tiles(looks, w, h);
    return out;
}

} // namespace zm::detect
