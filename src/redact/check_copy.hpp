// Is what the plan covers really covered? Looks at the pictures of a finished copy.
//
// It does not trust the pass that made them: solid cover must be black in all
// three planes, whatever was there before, and pixelated cover must be flat blocks.

#pragma once

#include "recording.hpp"
#include "redact_plan.hpp"

#include "dynamic_mask.hpp"   // plugins/privacy_mask
#include "mask_util.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <vector>

namespace zm::redact {

class CopyCheck {
public:
    // `pictures`: which frame of the scan each picture of the copy is, in order.
    // `zones`: in pixels, always black. `block`: the size of pixelated blocks, 0
    // for solid cover.
    CopyCheck(const Scan& scan, const std::vector<Cover>& plan, std::vector<int> pictures,
              const std::vector<std::vector<privacy::Pt>>& zones, int block)
        : scan_(scan), plan_(plan), pictures_(std::move(pictures)), block_(block), across_(scan.width / kCell),
          down_(scan.height / kCell), zones_(static_cast<size_t>(across_) * down_) {
        for (int y = 0; y < down_; ++y)
            for (int x = 0; x < across_; ++x)
                for (const auto& zone : zones) {
                    bool in = true;
                    for (const int px : {x * kCell - kEdge, (x + 1) * kCell + kEdge})
                        for (const int py : {y * kCell - kEdge, (y + 1) * kCell + kEdge})
                            in = in && privacy::point_in_polygon(zone, std::clamp(static_cast<float>(px), 0.5f, scan.width - 0.5f),
                                                                 std::clamp(static_cast<float>(py), 0.5f, scan.height - 0.5f));
                    if (in) zones_[static_cast<size_t>(y) * across_ + x] = true;
                }
    }

    // Throws std::runtime_error when the picture is not the next one that was
    // planned, or shows something it should not.
    void look(const Picture& p) {
        if (p.width != scan_.width || p.height != scan_.height) fail("the copy has another size than planned");
        if (!p.yuv420) fail("the copy has another pixel format than planned");
        if (seen_ >= pictures_.size()) fail("the copy has more pictures than planned");
        const int frame = pictures_[seen_++];
        // Times are rounded to what the file can hold, so the order says which it is.
        if (std::abs(p.pts_usec - (scan_.times[frame] - scan_.times[pictures_[0]])) > 20000)
            fail("a picture of the copy has another time than planned");
        const Cover& c = plan_[frame];
        black_ = zones_;
        std::vector<privacy::Rect> small;
        if (c.all) {
            std::fill(black_.begin(), black_.end(), true);
        } else if (block_ == 0) {
            for (const auto& b : c.boxes) {
                const auto r = rect(b);
                const int x0 = first(r.x0), y0 = first(r.y0), x1 = last(r.x1, scan_.width), y1 = last(r.y1, scan_.height);
                if (x0 >= x1 || y0 >= y1) small.push_back(r);
                for (int y = y0; y < y1; ++y)
                    for (int x = x0; x < x1; ++x) black_[static_cast<size_t>(y) * across_ + x] = true;
            }
        }
        for (int y = 0; y < down_; ++y)
            for (int x = 0; x < across_; ++x)
                if (black_[static_cast<size_t>(y) * across_ + x] && !is_black(p, x * kCell, y * kCell, (x + 1) * kCell, (y + 1) * kCell)) shows(p);
        // Too small to hold a whole cell away from its edge: the middle of it, and nothing
        // outside. The kept person can be right beside it.
        for (const auto& r : small) {
            const int x = (r.x0 + r.x1) / 2 & ~1, y = (r.y0 + r.y1) / 2 & ~1;
            if (r.valid() && !is_black(p, std::max(r.x0, x - 2), std::max(r.y0, y - 2), std::min(r.x1, x + 2), std::min(r.y1, y + 2), 2)) shows(p);
        }
        if (!c.all && block_ > 0) blocks(p, c);
    }

    // Throws when pictures are missing.
    void finish() const {
        if (seen_ != pictures_.size())
            fail("the copy has " + std::to_string(seen_) + " pictures instead of " + std::to_string(pictures_.size()));
    }
    size_t seen() const { return seen_; }

private:
    static constexpr int kCell = 8;        // pixels
    static constexpr int kEdge = 6;        // compression softens the edge of a box
    static constexpr int kBlack = 10;      // the brightest a covered cell may be
    static constexpr int kGrey = 5;        // how far from grey its colour may be
    static constexpr double kFlat = 2.0;   // the most the pixels of a block may differ from their mean, as a deviation

    [[noreturn]] static void fail(const std::string& why) { throw std::runtime_error(why); }
    [[noreturn]] void shows(const Picture& p) const {
        fail("the copy shows something that should be covered, at " + std::to_string(static_cast<double>(p.pts_usec) / 1e6) + " seconds");
    }
    // As privacy_mask rounds it.
    privacy::Rect rect(const Box& b) const {
        return privacy::expand_clamp({b.x, b.y, b.w, b.h, static_cast<float>(scan_.width), static_cast<float>(scan_.height)}, 0,
                                     scan_.width, scan_.height);
    }
    // The first and last whole cell well inside an edge. The picture's own edge is not softened.
    static int first(int at) { return at <= 0 ? 0 : (at + kEdge + kCell - 1) / kCell; }
    static int last(int at, int size) { return (at >= size ? size : std::max(0, at - kEdge)) / kCell; }

    struct Spread {
        double mean = 0, deviation = 0;
    };
    static Spread spread(const uint8_t* plane, int stride, int x0, int y0, int x1, int y1, int step) {
        double sum = 0, squares = 0;
        int n = 0;
        for (int y = y0; y < y1; y += step)
            for (int x = x0; x < x1; x += step, ++n) {
                const double v = plane[static_cast<size_t>(y) * stride + x];
                sum += v;
                squares += v * v;
            }
        if (n == 0) return {};
        return {sum / n, std::sqrt(std::max(0.0, squares / n - sum / n * (sum / n)))};
    }
    bool is_black(const Picture& p, int x0, int y0, int x1, int y1, int slack = 1) const {
        if (spread(p.plane[0], p.stride[0], x0, y0, x1, y1, 2).mean > kBlack * slack) return false;
        // Only colour that belongs to no pixel outside.
        const int cx0 = (x0 + 1) / 2, cy0 = (y0 + 1) / 2, cx1 = x1 / 2, cy1 = y1 / 2;
        if (cx0 >= cx1 || cy0 >= cy1) return true;
        for (const int c : {1, 2})
            if (std::abs(spread(p.plane[c], p.stride[c], cx0, cy0, cx1, cy1, 1).mean - 128) > kGrey * slack) return false;
        return true;
    }
    // A later box is drawn over an earlier one, so a block counts only where it is on top.
    void blocks(const Picture& p, const Cover& c) const {
        std::vector<privacy::Rect> rects;
        for (const auto& b : c.boxes)
            if (const auto r = rect(b); r.valid()) rects.push_back(r);
        const auto touches = [](const privacy::Rect& a, int x0, int y0, int x1, int y1) {
            return a.x0 < x1 && x0 < a.x1 && a.y0 < y1 && y0 < a.y1;
        };
        for (size_t n = 0; n < rects.size(); ++n) {
            const auto& r = rects[n];
            for (int y = r.y0; y < r.y1; y += block_)
                for (int x = r.x0; x < r.x1; x += block_) {
                    const int x0 = x + 4, y0 = y + 4, x1 = std::min(x + block_, r.x1) - 4, y1 = std::min(y + block_, r.y1) - 4;
                    if (x1 - x0 < 4 || y1 - y0 < 4) continue;
                    bool top = true;
                    for (size_t m = n + 1; top && m < rects.size(); ++m) top = !touches(rects[m], x, y, x + block_, y + block_);
                    for (int cy = y / kCell; top && cy <= std::min(down_ - 1, (y + block_) / kCell); ++cy)
                        for (int cx = x / kCell; top && cx <= std::min(across_ - 1, (x + block_) / kCell); ++cx)
                            top = !zones_[static_cast<size_t>(cy) * across_ + cx];
                    if (!top) continue;
                    if (spread(p.plane[0], p.stride[0], x0, y0, x1, y1, 1).deviation > kFlat) shows(p);
                    for (const int plane : {1, 2})
                        if (spread(p.plane[plane], p.stride[plane], (x0 + 1) / 2, (y0 + 1) / 2, x1 / 2, y1 / 2, 1).deviation > kFlat) shows(p);
                }
        }
    }

    const Scan& scan_;
    const std::vector<Cover>& plan_;
    std::vector<int> pictures_;
    int block_, across_, down_;
    std::vector<bool> zones_, black_;
    size_t seen_ = 0;
};

}  // namespace zm::redact
