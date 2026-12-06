// Working out the size of the frame privacy_mask was handed, and fitting
// regions and boxes to it.
//
// A decoded frame carries no dimensions in its header. They come from the
// decoder's DecodedFormat event for the stream, or from frame_width /
// frame_height in the config, and either is believed only when it accounts
// for the payload's byte count. Header-only so it can be unit tested.
#pragma once

#include "mask_util.hpp"

#include <cstddef>
#include <map>
#include <utility>
#include <vector>

namespace zm {
namespace privacy {

struct Size {
    int w = 0, h = 0;
    bool valid() const { return w > 0 && h > 0; }
    bool operator==(const Size& o) const { return w == o.w && h == o.h; }
};

// How a frame's pixels are laid out. Yuv420p is planar: a full-size luma plane,
// then two chroma planes of half the width and height (rounded up).
enum class Layout { Gray, Rgb24, Yuv420p };

inline std::size_t frame_bytes(Size s, Layout l) {
    const std::size_t px = static_cast<std::size_t>(s.w) * s.h;
    switch (l) {
        case Layout::Gray:  return px;
        case Layout::Rgb24: return px * 3;
        default:            return px + 2 * (static_cast<std::size_t>((s.w + 1) / 2) * ((s.h + 1) / 2));
    }
}

// Sizes decoders have announced, per stream. Two decode nodes can decode one
// stream at different scales, so a stream may have more than one.
class SizeBook {
public:
    void announce(int stream, Size s) {
        if (!s.valid()) return;
        auto& v = sizes_[stream];
        for (const Size& have : v) if (have == s) return;
        v.push_back(s);
        if (v.size() > 8) v.erase(v.begin());
    }

    // The size of a `payload`-byte frame on this stream: an announced size
    // that fits exactly, else the configured one if the payload is at least
    // that large (as before percent support). Invalid when neither fits.
    Size resolve(int stream, Layout layout, std::size_t payload, Size configured) const {
        auto it = sizes_.find(stream);
        if (it != sizes_.end())
            for (auto s = it->second.rbegin(); s != it->second.rend(); ++s)
                if (frame_bytes(*s, layout) == payload) return *s;
        if (configured.valid() && payload >= frame_bytes(configured, layout)) return configured;
        return {};
    }
    Size resolve(int stream, int channels, std::size_t payload, Size configured) const {
        return resolve(stream, channels == 1 ? Layout::Gray : Layout::Rgb24, payload, configured);
    }

private:
    std::map<int, std::vector<Size>> sizes_;
};

// Percent (0-100 of the frame) to pixels of `frame`.
inline std::vector<Pt> percent_to_pixels(const std::vector<Pt>& poly, Size frame) {
    std::vector<Pt> out;
    out.reserve(poly.size());
    for (const Pt& p : poly) out.push_back({p.x * frame.w / 100.0f, p.y * frame.h / 100.0f});
    return out;
}

// A polygon or rectangle on the luma plane, moved to a half-size chroma plane.
inline std::vector<Pt> halve(const std::vector<Pt>& poly) {
    std::vector<Pt> out;
    out.reserve(poly.size());
    for (const Pt& p : poly) out.push_back({p.x / 2, p.y / 2});
    return out;
}

}  // namespace privacy
}  // namespace zm
