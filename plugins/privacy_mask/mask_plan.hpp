// What to cover on each frame of a recording, worked out beforehand by whoever
// has seen all of it (zm-redact). Live masking knows only the boxes that have
// arrived so far; a plan also has the frames before a detector's first look.
//
// The file is one JSON object:
//   {"frame_w": 1920, "frame_h": 1080,
//    "frames": [{"pts_usec": 0, "boxes": [[x, y, w, h], ...]},
//               {"pts_usec": 40000, "all": true}]}
//
// A frame the plan does not list is covered whole. So is one with "all".

#pragma once

#include "dynamic_mask.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <istream>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace zm {
namespace privacy {

class MaskPlan {
public:
    struct Cover {
        bool all = false;
        std::vector<Box> boxes;
    };

    // Throws when the plan is not complete and well formed.
    static MaskPlan read(std::istream& in) {
        const auto j = nlohmann::json::parse(in);
        MaskPlan plan;
        const float w = j.at("frame_w").get<float>(), h = j.at("frame_h").get<float>();
        if (!(w > 0 && h > 0)) throw std::runtime_error("the plan needs frame_w and frame_h");
        for (const auto& f : j.at("frames").get<std::vector<nlohmann::json>>()) {
            // Two frames can share a time: cover what either needs.
            Cover& c = plan.frames_[f.at("pts_usec").get<uint64_t>()];
            c.all = c.all || f.value("all", false);
            if (!c.all && !f.contains("boxes")) throw std::runtime_error("a planned frame needs boxes or all");
            for (const auto& b : f.value("boxes", std::vector<std::vector<float>>())) {
                if (b.size() != 4) throw std::runtime_error("a planned box needs x, y, w and h");
                c.boxes.push_back({b[0], b[1], b[2], b[3], w, h});
            }
        }
        return plan;
    }

    const Cover& at(uint64_t pts) const {
        static const Cover whole{true, {}};
        const auto it = frames_.find(pts);
        return it == frames_.end() ? whole : it->second;
    }

private:
    std::unordered_map<uint64_t, Cover> frames_;
};

}  // namespace privacy
}  // namespace zm
