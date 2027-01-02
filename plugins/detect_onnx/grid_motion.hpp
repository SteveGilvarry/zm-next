#pragma once
// grid_motion.hpp - the motion gate's CPU side: which cells of a coarse luma grid
// changed since the previous picture, and the regions around them. The backends that
// decode on a GPU sample the grid there and hand it to compare(); the CPU backend uses
// update(). Also what part of the picture the detector gets to see for each mover.
// tests/test_cpu_picture.cpp.

#include "hw_backend.hpp"
#include "../common/movers.hpp"

#include <algorithm>
#include <cstdlib>
#include <vector>

namespace zm::hw {

using motion::CellBox;

inline Region joined(const Region& a, const Region& b) {
    const int x = std::min(a.x, b.x), y = std::min(a.y, b.y);
    return {x, y, std::max(a.x + a.w, b.x + b.w) - x, std::max(a.y + a.h, b.y + b.h) - y};
}
inline bool overlap(const Region& a, const Region& b) {
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

// The cells in picture pixels, with a fifth added on each side.
inline Region cells_to_region(const CellBox& b, int cell, int width, int height) {
    int x0 = b.minx * cell, y0 = b.miny * cell, x1 = (b.maxx + 1) * cell, y1 = (b.maxy + 1) * cell;
    const int mx = (x1 - x0) / 5, my = (y1 - y0) / 5;
    x0 = std::max(0, x0 - mx);
    y0 = std::max(0, y0 - my);
    x1 = std::min(width, x1 + mx);
    y1 = std::min(height, y1 + my);
    return {x0, y0, x1 - x0, y1 - y0};
}

// What the detector looks at for these movers, at most `most` parts of the picture. Each
// look is scaled to the detector's `net` x `net` input, so a part gets some of what is
// around the mover, and movers that fit one look share it. When there are too many, the
// closest share one: a mover is never left out.
inline std::vector<Region> look_regions(const std::vector<Region>& movers, int net, int width, int height, int most) {
    const auto wider = [](int& at, int& size, int want, int limit) {
        want = std::min(want, limit);
        if (size >= want) return;
        at = std::clamp(at + size / 2 - want / 2, 0, limit - want);
        size = want;
    };
    const auto area = [](const Region& r) { return static_cast<int64_t>(r.w) * r.h; };
    std::vector<Region> out;
    for (Region r : movers) {
        wider(r.x, r.w, net / 2, width);
        wider(r.y, r.h, net / 2, height);
        for (size_t i = 0; i < out.size();) {
            const Region both = joined(r, out[i]);
            if (overlap(r, out[i]) || (both.w <= net && both.h <= net)) {
                r = both;
                out.erase(out.begin() + static_cast<long>(i));
                i = 0;
            } else {
                ++i;
            }
        }
        out.push_back(r);
    }
    while (static_cast<int>(out.size()) > std::max(1, most)) {
        size_t a = 0, b = 1;
        int64_t least = INT64_MAX;
        for (size_t i = 0; i < out.size(); ++i)
            for (size_t k = i + 1; k < out.size(); ++k)
                if (const int64_t more = area(joined(out[i], out[k])) - area(out[i]) - area(out[k]); more < least) {
                    least = more;
                    a = i;
                    b = k;
                }
        out[a] = joined(out[a], out[b]);
        out.erase(out.begin() + static_cast<long>(b));
    }
    return out;
}

// The gate. It reads one luma sample per cell.
class GridMotion {
public:
    struct Params {
        int cell = 0;         // pixels; 0 = default for the picture size
        int threshold = 25;   // luma change that counts
        int min_cells = 0;    // 0 = default for the picture size
        int luma_jump = 0;    // ignore a picture whose mean luma moved by more; 0 = off
        bool per_mover = false;   // one region per mover, not one around everything
        void set(const MotionParams& m) {   // 0 keeps what is there
            if (m.downsample > 0) cell = m.downsample;
            if (m.pixel_threshold > 0) threshold = m.pixel_threshold;
            if (m.min_cells > 0) min_cells = m.min_cells;
            if (m.luma_jump > 0) luma_jump = m.luma_jump;
            if (m.regions > 0) per_mover = true;
        }
        int cell_for(int height) const { return cell > 0 ? cell : default_cell(height, per_mover); }
    };

    // Regions that changed since the previous picture; none for the first one, or
    // the first at a new size.
    std::vector<Region> update(const uint8_t* luma, int stride, int width, int height, const Params& p) {
        const int cell = p.cell_for(height), sw = width / cell, sh = height / cell;
        grid_.resize(static_cast<size_t>(sw) * sh);
        for (int j = 0; j < sh; ++j) {
            const uint8_t* row = luma + static_cast<size_t>(j) * cell * stride;
            uint8_t* out = grid_.data() + static_cast<size_t>(j) * sw;
            for (int i = 0; i < sw; ++i) out[i] = row[i * cell];
        }
        return compare(grid_.data(), width, height, p);
    }

    // The same, for a grid of width/cell by height/cell samples taken elsewhere.
    std::vector<Region> compare(const uint8_t* grid, int width, int height, const Params& p) {
        const int cell = p.cell_for(height), sw = width / cell, sh = height / cell, cells = sw * sh;
        const size_t n = static_cast<size_t>(cells);
        uint64_t sum = 0;
        for (size_t k = 0; k < n; ++k) sum += grid[k];
        const bool comparable = n > 0 && prev_.size() == n && sw == sw_;
        const double mean = n ? static_cast<double>(sum) / static_cast<double>(n) : 0;
        const bool jumped = comparable && p.luma_jump > 0 && std::abs(mean - mean_) > p.luma_jump;
        mean_ = mean;
        sw_ = sw;
        stats_ = {};
        stats_.cells = cells;
        if (!comparable) {
            prev_.assign(grid, grid + n);
            older_.clear();
            movers_.forget();
            return {};
        }

        mask_.assign(n, 0);
        CellBox all{sw, sh, -1, -1};
        for (int j = 0; j < sh; ++j) {
            for (int i = 0; i < sw; ++i) {
                const size_t k = static_cast<size_t>(j) * sw + i;
                const int d = std::abs(static_cast<int>(grid[k]) - static_cast<int>(prev_[k]));
                ++stats_.hist[std::min(d, MotionStats::kBins - 1)];
                if (d <= p.threshold) continue;
                const bool back = !older_.empty() && std::abs(static_cast<int>(grid[k]) - static_cast<int>(older_[k])) <= p.threshold;
                mask_[k] = back ? motion::kBack : motion::kFresh;
                ++all.changed;
                all.minx = std::min(all.minx, i); all.maxx = std::max(all.maxx, i);
                all.miny = std::min(all.miny, j); all.maxy = std::max(all.maxy, j);
            }
        }
        older_.swap(prev_);
        prev_.assign(grid, grid + n);
        stats_.changed = all.changed;
        if (!p.per_mover) {
            if (jumped || all.changed < (p.min_cells > 0 ? p.min_cells : motion::default_gate_cells(cells))) return {};
            return {cells_to_region(all, cell, width, height)};
        }

        if (jumped) mask_.assign(n, 0);
        std::vector<Region> out;
        for (const CellBox& g : movers_.find(mask_, sw, sh, p.min_cells)) add(out, cells_to_region(g, cell, width, height));
        return out;
    }

    const MotionStats& stats() const { return stats_; }

private:
    static constexpr size_t kTooMany = 200;   // regions; rain or snow, so one around them all

    // An object split across groups becomes one region.
    static void add(std::vector<Region>& out, Region r) {
        const bool all = out.size() >= kTooMany;
        for (size_t i = 0; i < out.size();) {
            if (all || overlap(r, out[i])) {
                r = joined(r, out[i]);
                out.erase(out.begin() + static_cast<long>(i));
                i = 0;
            } else {
                ++i;
            }
        }
        out.push_back(r);
    }

    std::vector<uint8_t> grid_, prev_, older_, mask_;
    motion::Movers movers_;
    int sw_ = 0;
    double mean_ = 0;
    MotionStats stats_;
};

}  // namespace zm::hw
