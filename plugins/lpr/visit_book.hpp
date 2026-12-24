#pragma once

// Follows tracked vehicles as visits: one visit per vehicle from when it is
// first seen until it has not been seen for a second of video time.
//
// The tracker's ids alone cannot do this. It counts detection messages, not
// time, and a detector sends none for an empty scene, so a car arriving long
// after another left can be given the same id. Frame times decide instead.
//
// Boxes arrive from the event thread and frames from the plugin's own thread, in
// no fixed order. at() needs a frame's boxes to be here: the engine waits for them.

#include "geometry.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace zm::lpr {

struct Tracked {
    int track_id = 0;
    std::string label;
    Box box;
};

struct Visit {
    uint64_t id = 0;
    int track_id = 0;
    std::string label;
    uint64_t first_pts = 0, last_pts = 0;
    Box first, last;
    bool moved = false;
    bool at_parked_spot = false;   // began where a parked car stands; moved is then: has left it
};

// How the vehicle crossed the picture: left, right, towards, away or still.
inline std::string direction(const Visit& v) {
    const float grew = v.first.h > 0 ? v.last.h / v.first.h : 1;
    if (grew > 1.5f) return "towards";
    if (grew < .67f) return "away";
    const float dx = (v.last.x + v.last.w / 2) - (v.first.x + v.first.w / 2);
    if (std::abs(dx) <= v.last.w / 2) return "still";
    return dx < 0 ? "left" : "right";
}

class VisitBook {
public:
    void add_boxes(uint64_t pts, std::vector<Tracked> boxes) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pts + kJump < newest_box_) {   // the camera reconnected and its clock restarted
            for (auto& [track, o] : open_) close(o);
            open_.clear();
            history_.clear();
        }
        newest_box_ = pts;

        Boxes entry{pts, {}};
        for (auto& t : boxes) {
            if (t.track_id <= 0 || t.box.w <= 0 || t.box.h <= 0) continue;   // 0: not tracked yet
            entry.items.emplace_back(update(pts, t), t.box);
        }
        history_.push_back(std::move(entry));
        while (history_.front().pts + kHistory < pts) history_.pop_front();
    }

    // The vehicles in the frame at `pts`, and where they are in it.
    std::vector<std::pair<Visit, Box>> at(uint64_t pts) {
        std::lock_guard<std::mutex> lock(mutex_);
        newest_frame_ = std::max(newest_frame_, pts);   // take_ended notices a jump back
        std::vector<std::pair<Visit, Box>> out;
        const auto next = std::lower_bound(history_.begin(), history_.end(), pts,
                                           [](const Boxes& b, uint64_t p) { return b.pts < p; });
        if (next == history_.end()) return out;
        if (next->pts == pts) {
            for (const auto& [id, box] : next->items)
                if (const Visit* v = find(id)) out.emplace_back(*v, box);
            return out;
        }
        if (next == history_.begin()) return out;
        const auto prev = std::prev(next);
        if (next->pts - pts > kMaxGap || pts - prev->pts > kMaxGap) return out;
        const float f = static_cast<float>(pts - prev->pts) / static_cast<float>(next->pts - prev->pts);
        for (const auto& [id, a] : prev->items)
            for (const auto& [id2, b] : next->items)
                if (id == id2)
                    if (const Visit* v = find(id))
                        out.emplace_back(*v, Box{a.x + f * (b.x - a.x), a.y + f * (b.y - a.y),
                                                 a.w + f * (b.w - a.w), a.h + f * (b.h - a.h)});
        return out;
    }

    // Visits that are over by frame time `now_pts`, each returned once.
    std::vector<Visit> take_ended(uint64_t now_pts) {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool jumped_back = now_pts + kJump < newest_frame_;
        newest_frame_ = now_pts;
        for (auto it = open_.begin(); it != open_.end();) {
            const uint64_t seen = it->second.visit.last_pts;
            if (now_pts > seen + kGone || (jumped_back && seen > now_pts + kHistory)) {
                close(it->second);
                it = open_.erase(it);
            } else {
                ++it;
            }
        }
        if (jumped_back)
            history_.erase(std::remove_if(history_.begin(), history_.end(),
                                          [&](const Boxes& b) { return b.pts > now_pts + kHistory; }),
                           history_.end());
        return std::exchange(ended_, {});
    }

    std::vector<Visit> close_all() {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [track, o] : open_) close(o);
        open_.clear();
        history_.clear();
        return std::exchange(ended_, {});
    }

private:
    static constexpr uint64_t kSecond = 1000000;
    static constexpr uint64_t kGone = kSecond, kJump = kSecond, kHistory = 2 * kSecond, kMaxGap = kSecond / 10;
    static constexpr uint64_t kStillToPark = 5 * kSecond, kSpotLife = 24 * 3600 * kSecond, kLeftLife = 60 * kSecond;
    static constexpr float kSameSpot = .6f, kStill = .8f;
    static constexpr float kInSpot = .8f, kLeftSpot = .5f, kFarSmaller = .25f;

    struct Boxes {
        uint64_t pts;
        std::vector<std::pair<uint64_t, Box>> items;   // visit id, box
    };
    struct Open {
        Visit visit;
        Box resting;              // where it has been since resting_since
        uint64_t resting_since;
        Box spot;                 // the parked spot it began in, if any
        uint64_t counted = 0;     // time at `resting` already added to its spot
        uint64_t given = 0;       // time added in all
    };
    // Where a car stood still. Passing cars hide a parked one again and again, so
    // `still` adds up over visits; from kStillToPark on it counts as parked.
    struct Spot {
        Box box;
        uint64_t seen, still;
        bool left = false;        // drove off, it seems
        bool parked() const { return still >= kStillToPark; }
        // Remembered for as long as it stood there: the next car to wait at the
        // same place for a gap in the traffic is another one.
        uint64_t life() const {
            const uint64_t t = std::clamp(still, kStillToPark, kSpotLife);
            return left ? std::min(t, kLeftLife) : t;
        }
    };

    uint64_t update(uint64_t pts, const Tracked& t) {
        auto it = open_.find(t.track_id);
        if (it != open_.end() && pts > it->second.visit.last_pts + kGone) {
            close(it->second);
            open_.erase(it);
            it = open_.end();
        }
        if (it == open_.end()) {
            Visit v;
            v.id = ++last_id_;
            v.track_id = t.track_id;
            v.label = t.label;
            v.first_pts = pts;
            v.first = t.box;
            Box where;
            forget_spots(pts);
            for (auto& s : spots_) {
                if (!s.parked() || share_inside(t.box, s.box) < kInSpot) continue;   // may be partly hidden
                v.at_parked_spot = true;
                where = s.box;
                break;
            }
            it = open_.emplace(t.track_id, Open{std::move(v), t.box, pts, where}).first;
        }
        Open& o = it->second;
        Visit& v = o.visit;
        v.last_pts = pts;
        v.last = t.box;
        if (iou(o.resting, t.box) < kStill) {
            o.resting = t.box;
            o.resting_since = pts;
            o.counted = 0;
        }
        if (v.at_parked_spot) {
            const bool left = share_inside(t.box, o.spot) < kLeftSpot || t.box.w * t.box.h < kFarSmaller * o.spot.w * o.spot.h;
            // Or a passing car took over its number: only an empty place is forgotten.
            if (Spot* s = spot(o.spot)) {
                if (left && !v.moved) s->left = true;
                else if (!v.moved && iou(t.box, s->box) >= kSameSpot) *s = {s->box, pts, s->still};
            }
            v.moved = v.moved || left;
            return v.id;
        }
        const float shift = std::hypot((t.box.x + t.box.w / 2) - (v.first.x + v.first.w / 2),
                                       (t.box.y + t.box.h / 2) - (v.first.y + v.first.h / 2));
        const float grew = t.box.h / v.first.h;
        const bool was_moved = v.moved;
        v.moved = v.moved || shift > t.box.w / 2 || grew > 1.25f || grew < .8f;
        // Kept up to date while it stands there: the tracker may find it again, under
        // another number, before this visit is over.
        const uint64_t still = pts - o.resting_since;
        if (v.moved && !was_moved) {
            // Cars waiting or starting at one place are not parked there: take their time back.
            if (Spot* s = spot(v.first)) s->still -= std::min(s->still, o.given);
            o.counted = 0;
        } else if (!v.moved || still >= kStillToPark) {
            forget_spots(pts);
            Spot* s = spot(t.box);
            if (!s) s = &spots_.emplace_back(Spot{t.box, pts, 0});
            s->seen = pts;
            s->still += still - o.counted;
            o.given += still - o.counted;
            o.counted = still;
        }
        return v.id;
    }

    void close(const Open& o) { ended_.push_back(o.visit); }

    Spot* spot(const Box& box) {
        const auto s = std::find_if(spots_.begin(), spots_.end(), [&](const Spot& have) { return iou(have.box, box) >= kSameSpot; });
        return s == spots_.end() ? nullptr : &*s;
    }

    void forget_spots(uint64_t now) {
        // A spot from before the clock restarted reads as "in the future": keep it.
        spots_.erase(std::remove_if(spots_.begin(), spots_.end(),
                                    [&](const Spot& s) { return now > s.seen + s.life(); }),
                     spots_.end());
    }

    // Open, or closed but not taken yet: late frames still belong to it.
    const Visit* find(uint64_t id) const {
        for (const auto& [track, o] : open_)
            if (o.visit.id == id) return &o.visit;
        for (const auto& v : ended_)
            if (v.id == id) return &v;
        return nullptr;
    }

    std::mutex mutex_;
    std::map<int, Open> open_;     // by track id
    std::deque<Boxes> history_;    // oldest first
    std::vector<Visit> ended_;
    std::vector<Spot> spots_;
    uint64_t newest_box_ = 0, newest_frame_ = 0, last_id_ = 0;
};

}  // namespace zm::lpr
