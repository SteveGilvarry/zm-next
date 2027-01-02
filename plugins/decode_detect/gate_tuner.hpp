// Self-tuning for decode_detect's motion gate.
//
// Two parts, both measured on recorded 4K road footage (docs/Performance.md):
//
//   Persistence   The gate only counts once it has fired on `persist_frames`
//                 frames in a row. A lone firing frame is almost always the
//                 texture shift at an H.264 keyframe, not movement.
//
//   Teaching      The detector grades the gate. When the gate keeps firing and
//                 inference keeps finding nothing that moved, the changed-cell
//                 count it needs goes up. While the gate is quiet, a full-frame
//                 inference every few seconds looks for what it missed; a find
//                 brings the count back down.
//
// "Moved" means a detection with no same-class box in nearly the same place in
// an inference from about a second earlier, so parked cars and other fixtures
// do not count either way.
//
// Header-only and free of backend types so it can be unit tested on any machine.
#pragma once

#include <algorithm>
#include <deque>
#include <optional>
#include <vector>

namespace zm::gate {

struct Box { int class_id = -1; float confidence = 0, x = 0, y = 0, w = 0, h = 0; };

inline float iou(const Box& a, const Box& b) {
    const float ix = std::max(0.0f, std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x));
    const float iy = std::max(0.0f, std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y));
    const float inter = ix * iy, uni = a.w * a.h + b.w * b.h - inter;
    return uni > 0 ? inter / uni : 0.0f;
}

struct Config {
    int persist_frames = 1;        // consecutive firing frames needed; 1 = every firing frame counts
    bool teach = false;            // let the detector adjust the gate
    double probe_interval_s = 5;   // full-frame look while the gate is quiet
    double min_scale = 0.2;        // limits on the multiplier applied to min_cells
    double max_scale = 8.0;
    int window = 50;               // graded firing frames per decision
    double useful_floor = 0.3;     // raise when fewer than this share found something that moved
    double raise = 1.25, lower = 0.7;
    float min_confidence = 0.5f;   // detections below this do not grade the gate
    float still_iou = 0.8f;        // overlap at which a box counts as not having moved
    double ref_min_age_s = 0.4, ref_max_age_s = 5, memory_s = 6;
};

class Tuner {
public:
    explicit Tuner(Config cfg = {}) : cfg_(cfg) {
        // A probe must be able to compare with the probe before it.
        cfg_.ref_max_age_s = std::max(cfg_.ref_max_age_s, 2 * cfg_.probe_interval_s + 1);
        cfg_.memory_s = std::max(cfg_.memory_s, cfg_.ref_max_age_s + 1);
        next_probe_gap_ = cfg_.probe_interval_s;
    }

    const Config& config() const { return cfg_; }
    double scale() const { return scale_; }
    unsigned long long probes() const { return probes_; }
    unsigned long long held() const { return held_; }

    // The picture has another size now, so no box can be compared with an earlier one.
    void start_over() { seen_.clear(); }

    // Persistence: feed the gate's verdict for every frame; true once it has
    // fired on enough frames in a row.
    bool accept(bool fired) {
        run_ = fired ? run_ + 1 : 0;
        const bool ok = fired && run_ >= cfg_.persist_frames;
        if (fired && !ok) ++held_;
        return ok;
    }

    // Should the caller run a full-frame inference on this quiet frame?
    bool probe_due(double t) {
        if (!cfg_.teach) return false;
        rewind_if_needed(t);
        return t - last_inference_ >= next_probe_gap_;
    }

    // The gate fired and inference ran on its regions. Returns the new scale
    // when this frame changed it.
    std::optional<double> fired(double t, const std::vector<Box>& dets) {
        if (!cfg_.teach) return std::nullopt;
        rewind_if_needed(t);
        const std::optional<bool> moved = grade(t, dets);
        next_probe_gap_ = cfg_.probe_interval_s;
        if (!moved) return std::nullopt;
        (*moved ? useful_ : useless_)++;
        if (useful_ + useless_ < cfg_.window) return std::nullopt;
        const double share = static_cast<double>(useful_) / (useful_ + useless_);
        useful_ = useless_ = 0;
        if (share >= cfg_.useful_floor) return std::nullopt;
        return set_scale(scale_ * cfg_.raise);
    }

    struct ProbeResult { bool moved = false; std::optional<double> scale; };

    // The gate was quiet and the caller ran a full-frame inference. `moved`
    // says whether it found something the gate should have fired on.
    ProbeResult probe(double t, const std::vector<Box>& dets) {
        ProbeResult out;
        if (!cfg_.teach) return out;
        rewind_if_needed(t);
        ++probes_;
        const std::optional<bool> moved = grade(t, dets);
        if (!moved) {                 // nothing recent to compare with: look again shortly
            next_probe_gap_ = cfg_.ref_min_age_s + 0.1;
            return out;
        }
        next_probe_gap_ = cfg_.probe_interval_s;
        if (*moved) {
            out.moved = true;
            useful_ = useless_ = 0;
            out.scale = set_scale(scale_ * cfg_.lower);
        }
        return out;
    }

private:
    struct Seen { double t; std::vector<Box> dets; };

    // Remember this inference and say whether it holds something that moved
    // since an earlier one. nullopt when there is no earlier one to compare with.
    std::optional<bool> grade(double t, const std::vector<Box>& dets) {
        const Seen* ref = nullptr;
        for (const Seen& s : seen_)
            if (t - s.t >= cfg_.ref_min_age_s && t - s.t <= cfg_.ref_max_age_s) ref = &s;
        std::optional<bool> moved;
        if (ref) {
            moved = false;
            for (const Box& d : dets) {
                if (d.confidence < cfg_.min_confidence) continue;
                const bool still = std::any_of(ref->dets.begin(), ref->dets.end(), [&](const Box& o) {
                    return o.class_id == d.class_id && iou(o, d) >= cfg_.still_iou;
                });
                if (!still) { moved = true; break; }
            }
        }
        seen_.push_back({t, dets});
        while (!seen_.empty() && t - seen_.front().t > cfg_.memory_s) seen_.pop_front();
        last_inference_ = t;
        return moved;
    }

    std::optional<double> set_scale(double s) {
        s = std::clamp(s, cfg_.min_scale, cfg_.max_scale);
        if (s == scale_) return std::nullopt;
        scale_ = s;
        return scale_;
    }

    // A looping file or a camera reconnect can restart the clock.
    void rewind_if_needed(double t) {
        if (t >= last_seen_t_) { last_seen_t_ = t; return; }
        seen_.clear();
        last_seen_t_ = t;
        last_inference_ = t - cfg_.probe_interval_s;
    }

    Config cfg_;
    int run_ = 0;
    double scale_ = 1.0;
    std::deque<Seen> seen_;
    double last_inference_ = -1e18, last_seen_t_ = -1e18, next_probe_gap_ = 5;
    int useful_ = 0, useless_ = 0;
    unsigned long long probes_ = 0, held_ = 0;
};

}  // namespace zm::gate
