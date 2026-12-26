#pragma once
// grid_motion.hpp - the motion gate's CPU side: which cells of a coarse luma grid
// changed since the previous picture, and the regions around them. The CPU backend
// samples the grid itself; the CUDA backend's per-mover gate copies its grid back
// from the GPU and uses mover_regions(). tests/test_cpu_picture.cpp.

#include "hw_backend.hpp"

#include <algorithm>
#include <cstdlib>
#include <vector>

namespace zm::hw {

struct GridBox {
    Region box;        // picture pixels
    int changed = 0;   // cells
};

// Cells minx..maxx by miny..maxy in picture pixels, with a fifth added on each side.
inline Region cells_to_region(int minx, int miny, int maxx, int maxy, int cell, int width, int height) {
    int x0 = minx * cell, y0 = miny * cell, x1 = (maxx + 1) * cell, y1 = (maxy + 1) * cell;
    const int mx = (x1 - x0) / 5, my = (y1 - y0) / 5;
    x0 = std::max(0, x0 - mx);
    y0 = std::max(0, y0 - my);
    x1 = std::min(width, x1 + mx);
    y1 = std::min(height, y1 + my);
    return {x0, y0, x1 - x0, y1 - y0};
}

// One region per connected group of at least min_cells changed cells. Overlapping
// regions are merged, and the largest max_regions kept. `mask` is 1 where a cell
// changed, and is used up.
inline std::vector<GridBox> mover_regions(std::vector<uint8_t>& mask, int sw, int sh, int cell, int width, int height,
                                          int min_cells, int max_regions) {
    std::vector<GridBox> regions;
    std::vector<int> stack;
    const int nb[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
    for (int j = 0; j < sh; ++j) {
        for (int i = 0; i < sw; ++i) {
            if (mask[j * sw + i] != 1) continue;
            int minx = i, miny = j, maxx = i, maxy = j, cnt = 0;
            stack.clear(); stack.push_back(j * sw + i); mask[j * sw + i] = 2;
            while (!stack.empty()) {
                const int c = stack.back(); stack.pop_back(); ++cnt;
                const int ci = c % sw, cj = c / sw;
                minx = std::min(minx, ci); maxx = std::max(maxx, ci);
                miny = std::min(miny, cj); maxy = std::max(maxy, cj);
                for (auto& d : nb) {
                    const int ni = ci + d[0], nj = cj + d[1];
                    if (ni < 0 || nj < 0 || ni >= sw || nj >= sh) continue;
                    if (mask[nj * sw + ni] == 1) { mask[nj * sw + ni] = 2; stack.push_back(nj * sw + ni); }
                }
            }
            if (cnt >= min_cells) regions.push_back({cells_to_region(minx, miny, maxx, maxy, cell, width, height), cnt});
        }
    }

    // An object split across groups becomes one region.
    auto overlaps = [](const Region& a, const Region& b) {
        return !(a.x + a.w <= b.x || b.x + b.w <= a.x || a.y + a.h <= b.y || b.y + b.h <= a.y);
    };
    for (bool merged = true; merged;) {
        merged = false;
        for (size_t i = 0; i < regions.size() && !merged; ++i)
            for (size_t k = i + 1; k < regions.size(); ++k)
                if (overlaps(regions[i].box, regions[k].box)) {
                    Region& a = regions[i].box;
                    const Region& b = regions[k].box;
                    const int x0 = std::min(a.x, b.x), y0 = std::min(a.y, b.y);
                    const int x1 = std::max(a.x + a.w, b.x + b.w), y1 = std::max(a.y + a.h, b.y + b.h);
                    a = {x0, y0, x1 - x0, y1 - y0};
                    regions[i].changed += regions[k].changed;
                    regions.erase(regions.begin() + static_cast<long>(k));
                    merged = true;
                    break;
                }
    }

    if (static_cast<int>(regions.size()) > max_regions) {
        std::sort(regions.begin(), regions.end(), [](const GridBox& a, const GridBox& b) {
            return static_cast<long>(a.box.w) * a.box.h > static_cast<long>(b.box.w) * b.box.h;
        });
        regions.resize(static_cast<size_t>(max_regions));
    }
    return regions;
}

// The gate for a picture in ordinary memory. It reads one luma sample per cell, as
// the CUDA gate does, so both fire on the same pictures.
class GridMotion {
public:
    struct Params {
        int cell = 8;         // pixels
        int threshold = 25;   // luma change that counts
        int min_cells = 0;    // 0 = default for the picture size
        int luma_jump = 0;    // ignore a picture whose mean luma moved by more; 0 = off
        int max_regions = 8;
        bool per_mover = false;   // one region per mover, not one around everything
    };

    // Regions that changed since the previous picture; none for the first one, or
    // the first at a new size.
    std::vector<Region> update(const uint8_t* luma, int stride, int width, int height, const Params& p) {
        const int sw = width / p.cell, sh = height / p.cell;
        const size_t n = static_cast<size_t>(sw) * sh;
        cur_.resize(n);
        uint64_t sum = 0;
        for (int j = 0; j < sh; ++j) {
            const uint8_t* row = luma + static_cast<size_t>(j) * p.cell * stride;
            uint8_t* out = cur_.data() + static_cast<size_t>(j) * sw;
            for (int i = 0; i < sw; ++i) {
                out[i] = row[i * p.cell];
                sum += out[i];
            }
        }
        const bool comparable = n > 0 && prev_.size() == n && sw == sw_;
        const double mean = n ? static_cast<double>(sum) / static_cast<double>(n) : 0;
        const bool jumped = comparable && p.luma_jump > 0 && std::abs(mean - mean_) > p.luma_jump;
        mean_ = mean;
        sw_ = sw;
        stats_ = {};
        stats_.cells = static_cast<int>(n);
        if (!comparable) {
            prev_.swap(cur_);
            return {};
        }

        mask_.assign(n, 0);
        int minx = sw, miny = sh, maxx = -1, maxy = -1;
        for (int j = 0; j < sh; ++j) {
            for (int i = 0; i < sw; ++i) {
                const size_t k = static_cast<size_t>(j) * sw + i;
                const int d = std::abs(static_cast<int>(cur_[k]) - static_cast<int>(prev_[k]));
                ++stats_.hist[std::min(d, MotionStats::kBins - 1)];
                if (d <= p.threshold) continue;
                mask_[k] = 1;
                ++stats_.changed;
                minx = std::min(minx, i); maxx = std::max(maxx, i);
                miny = std::min(miny, j); maxy = std::max(maxy, j);
            }
        }
        prev_.swap(cur_);
        const int cells = static_cast<int>(n);
        const int need = p.min_cells > 0 ? p.min_cells : p.per_mover ? default_mover_cells(cells) : default_gate_cells(cells);
        if (jumped || stats_.changed < need) return {};
        if (!p.per_mover) return {cells_to_region(minx, miny, maxx, maxy, p.cell, width, height)};
        std::vector<Region> out;
        for (const auto& r : mover_regions(mask_, sw, sh, p.cell, width, height, need, p.max_regions)) out.push_back(r.box);
        return out;
    }

    const MotionStats& stats() const { return stats_; }

private:
    std::vector<uint8_t> cur_, prev_, mask_;
    int sw_ = 0;
    double mean_ = 0;
    MotionStats stats_;
};

}  // namespace zm::hw
