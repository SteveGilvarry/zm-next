#pragma once
// movers.hpp - which of the changed cells of a coarse picture are something that moves.
// For the motion gates of decode_detect, detect_onnx (grid_motion.hpp) and motion_gate.
// Tested in detect_onnx/tests/test_cpu_picture.cpp.

#include <algorithm>
#include <cstdint>
#include <vector>

namespace zm::motion {

// Changed cells: a group of neighbours, or all of them.
struct CellBox {
    int minx, miny, maxx, maxy;
    int changed = 0;
    int fresh = 0;   // of those, how many show something that was not there two pictures ago
};

// How many cells must change: anywhere in the picture, and next to each other. The first is
// a share of the picture, and a person 100 pixels high in 1080p changes less than that. The
// second is measured in docs/Performance.md.
inline int default_gate_cells(int cells) { return cells / 400 > 8 ? cells / 400 : 8; }
inline int default_mover_cells(int cells) { return cells > 60000 ? 4 : cells > 30000 ? 3 : 2; }   // 4K, 1080p, smaller

// The groups of at least min_cells changed cells that touch, corners too. `mask` is kFresh
// or kBack where a cell changed, and is used up.
constexpr uint8_t kFresh = 1, kBack = 2;   // kBack: to what it was two pictures ago
inline std::vector<CellBox> cell_groups(std::vector<uint8_t>& mask, int sw, int sh, int min_cells) {
    std::vector<CellBox> out;
    std::vector<int> stack;
    for (int k = 0; k < sw * sh; ++k) {
        if (!mask[k]) continue;
        CellBox b{sw, sh, -1, -1};
        const auto take = [&](int c) {
            ++b.changed;
            b.fresh += mask[c] == kFresh;
            mask[c] = 0;
            stack.push_back(c);
        };
        take(k);
        while (!stack.empty()) {
            const int c = stack.back(), ci = c % sw, cj = c / sw;
            stack.pop_back();
            b.minx = std::min(b.minx, ci); b.maxx = std::max(b.maxx, ci);
            b.miny = std::min(b.miny, cj); b.maxy = std::max(b.maxy, cj);
            for (int j = std::max(0, cj - 1); j <= std::min(sh - 1, cj + 1); ++j)
                for (int i = std::max(0, ci - 1); i <= std::min(sw - 1, ci + 1); ++i)
                    if (mask[j * sw + i]) take(j * sw + i);
        }
        if (b.changed >= min_cells) out.push_back(b);
    }
    return out;
}

// Noise and the pulse at a keyframe make small groups too, but somewhere else each time. So a
// small group counts when there was one near it in the look before, and a large one at once.
// Near is further for larger groups: with a look a second, somebody who walks is several times
// their own width away in the next.
// Something that shows in one picture only is a group twice, when it comes and when it goes,
// so a few cells of the group must be fresh.
class Movers {
public:
    // min_cells 0 = the default for this many cells. `mask` as in cell_groups().
    std::vector<CellBox> find(std::vector<uint8_t>& mask, int sw, int sh, int min_cells = 0) {
        const int large = default_gate_cells(sw * sh);
        auto groups = cell_groups(mask, sw, sh, min_cells > 0 ? min_cells : default_mover_cells(sw * sh));
        std::vector<CellBox> out;
        for (const CellBox& g : groups)
            if (g.fresh >= kFew && (g.changed >= large || std::any_of(before_.begin(), before_.end(), [&](const CellBox& b) {
                    const int reach = reach_of(g, b);
                    return g.minx <= b.maxx + reach && b.minx <= g.maxx + reach && g.miny <= b.maxy + reach && b.miny <= g.maxy + reach;
                })))
                out.push_back(g);
        before_ = std::move(groups);
        return out;
    }
    void forget() { before_.clear(); }

private:
    static constexpr int kNear = 4, kFew = 2;   // cells
    // Noise makes groups up to 3 cells long. Measured in docs/Performance.md.
    static int reach_of(const CellBox& a, const CellBox& b) {
        const int size = std::min(std::max(a.maxx - a.minx, a.maxy - a.miny), std::max(b.maxx - b.minx, b.maxy - b.miny)) + 1;
        return std::max(kNear, 6 * (size - 3));
    }
    std::vector<CellBox> before_;               // the groups of the look before
};

}  // namespace zm::motion
