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

// How much of `b` is inside `outer`, 0 to 1.
inline float share_inside(const Box& b, const Box& outer) {
    const float w = std::min(outer.x + outer.w, b.x + b.w) - std::max(outer.x, b.x);
    const float h = std::min(outer.y + outer.h, b.y + b.h) - std::max(outer.y, b.y);
    return w > 0 && h > 0 ? w * h / (b.w * b.h) : 0;
}

}  // namespace zm::lpr
