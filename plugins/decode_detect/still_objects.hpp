// Which detections are of something that stays put, such as a parked car.
//
// Movement anywhere near a parked car gets it detected again. Those detections
// are marked `still` and raise no alarm. Whatever really moves leaves its place
// within seconds, so a wrong mark can only delay an alarm, not lose it.
//
// Header-only and free of backend types so it can be unit tested on any machine.
#pragma once

#include "gate_tuner.hpp"   // Box, iou

#include <algorithm>
#include <string>
#include <vector>

namespace zm::gate {

// The detector calls one vehicle a car in one frame and a truck in the next.
inline std::string same_thing(const std::string& kind) {
    return kind == "truck" || kind == "bus" ? "car" : kind;
}

// The time of a look, from timestamps that can go back. A camera's own clock does that a
// little now and then, and time goes on from there. More than that starts over.
class LookClock {
public:
    // False when it starts over. now() is the time of this look then.
    bool tick(double t) {
        const bool back = t + ahead_ < now_, jumped = now_ - t - ahead_ > kLittle;
        if (back) ahead_ = jumped ? 0 : now_ - t;
        now_ = t + ahead_;
        return !(back && jumped);
    }
    double now() const { return now_; }

private:
    static constexpr double kLittle = 2;   // seconds; the capture passes no more on
    double now_ = -1e18, ahead_ = 0;
};

class StillObjects {
public:
    // `after_s`: seconds something must have been seen at rest. 0 marks nothing.
    // `period_s`: seconds between looks when the analysis rate is limited.
    // `gap_s`: looks come at odd times, up to this far apart. What is in the same place in
    // two looks running was there all the while. Give seen() the looks that found nothing too.
    explicit StillObjects(double after_s = 0, double period_s = 0, double gap_s = 0)
        : after_(after_s), sighting_(std::max(1.0, 2.5 * period_s)), gap_(gap_s) {}

    // The picture has another size now: no place is where it was.
    void start_over() { places_.clear(); }

    // One inference at time `t` found `boxes`, `kinds[i]` naming boxes[i].
    // Returns which of them are still.
    std::vector<bool> seen(double t, const std::vector<Box>& boxes, const std::vector<std::string>& kinds) {
        std::vector<bool> out(boxes.size(), false);
        if (after_ <= 0) return out;
        const double previous = clock_.now();
        if (!clock_.tick(t)) places_.clear();   // a looping file, or the camera reconnected
        t = clock_.now();
        const size_t known = places_.size();   // boxes of one inference don't vouch for each other
        for (size_t i = 0; i < boxes.size(); ++i) {
            const std::string kind = same_thing(kinds[i]);
            Place* best = nullptr;
            float overlap = kSame;
            for (size_t p = 0; p < known; ++p) {
                if (places_[p].kind != kind) continue;
                const float o = iou(places_[p].box, boxes[i]);
                if (o >= overlap) { best = &places_[p]; overlap = o; }
                if (is_still(places_[p]) && share_inside(boxes[i], places_[p].box) >= kInside) out[i] = true;
            }
            if (!best) {
                places_.push_back({kind, boxes[i], t, t, 0});
                continue;
            }
            const double since = t - best->last;
            if (since > sighting_ && (best->last < previous || since > gap_)) best->start = t;
            // Traffic crosses the same spots all day, but each car only for a moment.
            else if (t - best->start >= kLinger) best->rested += best->rested_from(t, since);
            best->last = t;
            if (is_still(*best)) out[i] = true;
        }
        places_.erase(std::remove_if(places_.begin(), places_.end(), [&](const Place& p) {
                          return t - p.last > (p.rested > 0 ? kForget : sighting_);
                      }), places_.end());
        return out;
    }

private:
    struct Place {
        std::string kind;
        Box box;             // where it was first seen
        double start, last;  // of the current sighting
        double rested;       // seconds seen at rest, over all sightings
        // The first credit of a sighting is for all of it so far.
        double rested_from(double t, double since) const { return last - start < kLinger ? t - start : since; }
    };

    static constexpr float kSame = 0.85f;     // overlap at which it hasn't moved
    static constexpr float kInside = 0.8f;    // share of a cut-off box inside the whole one
    static constexpr double kLinger = 2;      // seconds in one place before it counts as resting
    static constexpr double kForget = 12 * 3600;

    bool is_still(const Place& p) const { return p.rested >= after_; }

    static float share_inside(const Box& a, const Box& b) {
        const float w = std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x);
        const float h = std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y);
        return w > 0 && h > 0 && a.w * a.h > 0 ? w * h / (a.w * a.h) : 0.0f;
    }

    double after_;
    double sighting_;   // seconds without it that end a sighting
    double gap_;        // unless nobody looked meanwhile, for up to this long
    LookClock clock_;
    std::vector<Place> places_;
};

}  // namespace zm::gate
