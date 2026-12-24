#pragma once

#include <algorithm>

namespace zm::lpr {

struct Box { float x = 0, y = 0, w = 0, h = 0; };   // pixels, top-left corner and size

inline float iou(const Box& a, const Box& b) {
    const float w = std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x);
    const float h = std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y);
    if (w <= 0 || h <= 0) return 0;
    return w * h / (a.w * a.h + b.w * b.h - w * h);
}

}  // namespace zm::lpr
