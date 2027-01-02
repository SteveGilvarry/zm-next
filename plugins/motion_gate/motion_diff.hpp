#pragma once

// Pure, dependency-free luma-diff helpers for the lightweight motion gate.
// Kept separate from the plugin so they can be unit-tested without the ABI.

#include "../common/movers.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace zm::motiongate {

enum class PixFmt { RGB24, GRAY8, YUV420P };

// Extract a downsampled luma image by sampling every `step`-th pixel in x and y.
// For GRAY8 / YUV420P the first w*h bytes are the luma plane; for RGB24 luma is
// computed as 0.299R + 0.587G + 0.114B (fixed-point). `out` is resized to dw*dh.
inline void downsample_luma(const uint8_t* buf, PixFmt fmt, int w, int h, int step,
                            std::vector<uint8_t>& out, int& dw, int& dh) {
    if (step < 1) step = 1;
    dw = (w + step - 1) / step;
    dh = (h + step - 1) / step;
    out.resize(static_cast<size_t>(dw) * dh);
    size_t oi = 0;
    for (int y = 0; y < h; y += step) {
        for (int x = 0; x < w; x += step) {
            uint8_t l;
            if (fmt == PixFmt::RGB24) {
                const uint8_t* p = buf + (static_cast<size_t>(y) * w + x) * 3;
                l = static_cast<uint8_t>((p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8);
            } else {
                l = buf[static_cast<size_t>(y) * w + x];  // luma plane
            }
            out[oi++] = l;
        }
    }
}

// Count luma samples whose absolute difference exceeds `threshold`. Returns -1 if
// the two buffers differ in size (e.g. a resolution change).
inline int count_changed(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b,
                         int threshold) {
    if (a.size() != b.size()) return -1;
    int changed = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        int d = static_cast<int>(a[i]) - static_cast<int>(b[i]);
        if (d < 0) d = -d;
        if (d > threshold) ++changed;
    }
    return changed;
}

// What a picture is compared with: the one before it and, with `seconds`, also an average
// of about that long. Something small or slow hardly differs from the picture before, but
// it does from the average, which has not caught up with it yet.
class Reference {
public:
    explicit Reference(double seconds = 0) : seconds_(seconds) {}

    // How many samples of `cur`, taken at `t` seconds, differ by more than `threshold` from
    // the picture before or from the average, whichever is more. -1 for the first picture.
    int changed(const std::vector<uint8_t>& cur, int threshold, double t) {
        const double since = t - last_;
        last_ = t;
        int n = previous_.empty() ? -1 : count_changed(previous_, cur, threshold);
        mask_.assign(cur.size(), 0);
        if (n > 0)
            for (size_t i = 0; i < cur.size(); ++i)
                if (apart(cur[i], previous_[i], threshold))
                    mask_[i] = older_.size() == cur.size() && !apart(cur[i], older_[i], threshold) ? motion::kBack : motion::kFresh;
        older_.swap(previous_);
        previous_ = cur;
        if (seconds_ <= 0) return n;
        if (average_.size() != cur.size() || since < 0) {   // since: the camera's clock restarted
            average_.assign(cur.begin(), cur.end());
            return n;
        }
        const float share = static_cast<float>(1 - std::exp(-since / seconds_));
        const float limit = static_cast<float>(threshold);
        int off = 0;
        for (size_t i = 0; i < cur.size(); ++i) {
            const float d = static_cast<float>(cur[i]) - average_[i];
            off += std::fabs(d) > limit;
            average_[i] += d * share;
        }
        return off > n ? off : n;
    }

    // For motion::Movers: which samples of the last picture differ from the one before.
    std::vector<uint8_t>& mask() { return mask_; }

private:
    static bool apart(uint8_t a, uint8_t b, int threshold) { return std::abs(static_cast<int>(a) - static_cast<int>(b)) > threshold; }

    double seconds_;
    double last_ = 0;
    std::vector<uint8_t> previous_, older_, mask_;
    std::vector<float> average_;
};

}  // namespace zm::motiongate
