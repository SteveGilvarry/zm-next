#pragma once

// Follows tracked vehicles as visits: one visit per vehicle from when it is
// first seen until it has not been seen for a second of video time.
//
// The tracker's ids cannot do this. It counts detection messages, not time, so a
// car arriving long after another left can be given the same id, and in traffic
// ids jump between a parked car and the ones passing in front of it. So boxes are
// matched here by where each vehicle should be by now. The id only tells that the
// tracker has seen a thing often enough to take it for real.
//
// A vehicle hidden for a moment by a pole or a tree is one visit too: a visit that
// begins ahead of where another just vanished, going the same way, continues it.
//
// Boxes arrive from the event thread and frames from the plugin's own thread, in
// no fixed order. at() needs a frame's boxes to be here: the engine waits for them.

#include "geometry.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <list>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace zm::lpr {

struct Tracked {
    int track_id = 0;   // 0: the tracker isn't sure of it yet
    std::string label;
    Box box;
};

struct Visit {
    uint64_t id = 0;
    int track_id = 0;              // the latest
    std::string label;
    uint64_t first_pts = 0, last_pts = 0;
    Box first, last;
    int boxes = 0;                 // how often it was seen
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
    // With `by_number` the track ids are to be trusted: whoever gave them followed
    // these things already.
    explicit VisitBook(bool by_number = false) : by_number_(by_number) {}

    void add_boxes(uint64_t pts, std::vector<Tracked> boxes) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pts + kJump < newest_box_) {   // the camera reconnected and its clock restarted
            for (auto& o : open_) close(o);
            open_.clear();
            history_.clear();
        }
        newest_box_ = pts;
        boxes.erase(std::remove_if(boxes.begin(), boxes.end(), [](const Tracked& t) { return t.box.w <= 0 || t.box.h <= 0; }),
                    boxes.end());
        forget_spots(pts);

        Boxes entry{pts, {}};
        const std::vector<Open*> owner = match(pts, boxes);
        for (size_t i = 0; i < boxes.size(); ++i) {
            if (!owner[i]) continue;
            update(*owner[i], pts, boxes[i]);
            entry.items.emplace_back(owner[i]->visit.id, boxes[i].box);
        }
        history_.push_back(std::move(entry));
        join(pts);
        // Times before zero wrap round, so no sums here: this must stop at the newest entry.
        while (history_.front().pts < pts && pts - history_.front().pts > kHistory) history_.pop_front();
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
        for (const auto& [id, a] : prev->items) {
            const auto same = std::find_if(next->items.begin(), next->items.end(), [&, id = id](const auto& i) { return i.first == id; });
            if (same == next->items.end()) continue;
            const Box& b = same->second;
            if (const Visit* v = find(id))
                out.emplace_back(*v, Box{a.x + f * (b.x - a.x), a.y + f * (b.y - a.y),
                                         a.w + f * (b.w - a.w), a.h + f * (b.h - a.h)});
        }
        return out;
    }

    // Visits that are over by frame time `now_pts`, each returned once.
    std::vector<Visit> take_ended(uint64_t now_pts) {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool jumped_back = now_pts + kJump < newest_frame_;
        newest_frame_ = now_pts;
        for (auto it = open_.begin(); it != open_.end();) {
            const uint64_t seen = it->visit.last_pts;
            if (now_pts > seen + kGone + (may_be_hidden(*it) ? kHidden : 0) || (jumped_back && seen > now_pts + kHistory)) {
                close(*it);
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

    // Visits found to be the rest of an earlier one, and the id of that one.
    std::vector<std::pair<Visit, uint64_t>> take_joined() {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::exchange(joined_, {});
    }

    std::vector<Visit> close_all() {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& o : open_) close(o);
        open_.clear();
        history_.clear();
        return std::exchange(ended_, {});
    }

private:
    static constexpr uint64_t kSecond = 1000000;
    static constexpr uint64_t kGone = kSecond, kJump = kSecond, kHistory = 2 * kSecond, kMaxGap = kSecond / 10;
    static constexpr uint64_t kStillToPark = 5 * kSecond, kStands = kSecond, kShortest = 10 * kSecond, kSpotLife = 24 * 3600 * kSecond, kLeftLife = 60 * kSecond;
    static constexpr float kSameSpot = .6f, kStill = .8f;
    static constexpr float kInSpot = .8f, kLeftSpot = .5f, kFarSmaller = .15f, kMoreShows = 5;
    static constexpr float kMatch = .3f, kSame = .85f;             // overlap with where it should be by now
    static constexpr float kSettle = .12f * kSecond;               // speed is an average over about this long
    // A vehicle coming out from behind something.
    static constexpr uint64_t kHidden = 2 * kSecond, kVanished = kSecond / 5, kProven = 3 * kSecond / 10,
                              kLongest = 5 * kSecond / 2;
    static constexpr float kReach = 4, kCreeps = .1f, kAhead = .8f, kHeights = 2.2f;

    struct Boxes {
        uint64_t pts;
        std::vector<std::pair<uint64_t, Box>> items;   // visit id, box
    };
    struct Open {
        Visit visit;
        Box resting;              // where it has been since resting_since
        uint64_t resting_since;
        Box spot;                 // the parked spot it began in, or the most seen of it before it moved
        Box speed{};              // change of the box per microsecond
        uint64_t counted = 0;     // time at `resting` already added to its spot
        uint64_t given = 0;       // time added in all
        uint64_t left_pts = 0;    // when it left `spot`
        uint64_t given_pts = 0;   // when it was last seen at its parked spot
        uint64_t seen_before = 0; // when the spot was seen before that, by another visit
        bool stood = false;       // stood at its parked spot, rather than passing through
        bool joined = false;      // has its first part already
    };
    // Where a car stood still. Passing cars hide a parked one again and again, so
    // `still` adds up over visits; from kStillToPark on it counts as parked.
    struct Spot {
        Box box;
        uint64_t seen, still;
        uint64_t stood = 0;       // when a car was last standing there, not just passing through
        bool left = false;        // drove off, it seems
        bool proven = false;      // something stood there, so the size is right
        bool parked() const { return still >= kStillToPark; }
        // Remembered for as long as it stood there: the next car to wait at the
        // same place for a gap in the traffic is another one.
        uint64_t life() const {
            const uint64_t t = std::clamp(still, kShortest, kSpotLife);
            return left ? std::min(t, kLeftLife) : t;
        }
    };

    // Which visit each box belongs to; new ones are opened here. A box nobody
    // claims and the tracker has no number for yet belongs to none.
    std::vector<Open*> match(uint64_t pts, const std::vector<Tracked>& boxes) {
        std::vector<Open*> owner(boxes.size(), nullptr);
        std::vector<const Open*> taken;
        const auto give = [&](size_t i, Open* o) {
            owner[i] = o;
            taken.push_back(o);
        };
        const auto is_taken = [&](const Open& o) { return std::find(taken.begin(), taken.end(), &o) != taken.end(); };
        const auto at_spot = [&](const Spot& s) {
            const auto o = std::find_if(open_.begin(), open_.end(), [&](const Open& have) {
                return have.visit.at_parked_spot && !have.visit.moved && pts <= have.visit.last_pts + kGone && iou(have.spot, s.box) >= kSameSpot;
            });
            return o == open_.end() ? nullptr : &*o;
        };

        for (size_t i = 0; by_number_ && i < boxes.size(); ++i)
            for (auto& o : open_)
                if (o.visit.track_id == boxes[i].track_id && pts <= o.visit.last_pts + kGone && !is_taken(o)) give(i, &o);

        // 1. A parked car seen whole. It is there whatever passes in front of it.
        for (size_t i = 0; i < boxes.size(); ++i)
            for (const auto& s : spots_)
                if (Open* o = !owner[i] && s.parked() && iou(boxes[i].box, s.box) >= kSame ? at_spot(s) : nullptr; o && !is_taken(*o)) give(i, o);

        // 2. Every other vehicle where it should be by now, best match first.
        struct Pair { float overlap; Open* open; size_t box; };
        std::vector<Pair> pairs;
        for (auto& o : open_) {
            if (by_number_ || is_taken(o) || pts > o.visit.last_pts + kGone) continue;
            const bool rests = o.visit.last_pts > o.resting_since + kSecond;   // starts slowly; doesn't jump onto a passing car
            for (size_t i = 0; i < boxes.size(); ++i) {
                if (owner[i]) continue;
                float overlap = iou(expected(o, pts), boxes[i].box);
                if (o.visit.at_parked_spot && !o.visit.moved) overlap = std::max(iou(o.spot, boxes[i].box), iou(o.visit.last, boxes[i].box));
                // Traffic hides or uncovers a part of it.
                if (rests && !o.visit.moved && in_place(boxes[i].box, o.spot)) overlap = std::max(overlap, kSameSpot);
                if (overlap >= (rests ? kSameSpot : kMatch)) pairs.push_back({overlap, &o, i});
            }
        }
        std::stable_sort(pairs.begin(), pairs.end(), [](const Pair& a, const Pair& b) { return a.overlap > b.overlap; });
        for (const auto& p : pairs)
            if (!owner[p.box] && !is_taken(*p.open)) give(p.box, p.open);

        // 3. A parked car partly hidden, or seen again; then what is new.
        for (size_t i = 0; i < boxes.size(); ++i) {
            if (owner[i]) continue;
            const Box& box = boxes[i].box;
            const Spot* spot = spot_of(box, true);
            if (spot)
                if (Open* o = at_spot(*spot)) {
                    if (!is_taken(*o)) give(i, o);
                    continue;
                }
            if (boxes[i].track_id <= 0) continue;
            // The detector sometimes draws two boxes on one car.
            const bool double_box = [&] {
                for (size_t k = 0; k < boxes.size(); ++k)
                    if (owner[k] && (share_inside(box, boxes[k].box) >= kInSpot || iou(box, boxes[k].box) >= kSameSpot)) return true;
                return false;
            }();
            if (double_box) continue;
            Open o{};
            o.visit.id = ++last_id_;
            o.visit.track_id = boxes[i].track_id;
            o.visit.label = boxes[i].label;
            o.visit.first_pts = o.visit.last_pts = o.resting_since = pts;
            o.visit.first = o.visit.last = o.resting = box;
            o.visit.at_parked_spot = spot;
            o.spot = spot ? spot->box : box;
            give(i, &open_.emplace_back(std::move(o)));
        }
        return owner;
    }

    static Box expected(const Open& o, uint64_t pts) {
        const auto dt = static_cast<float>(pts - o.visit.last_pts);
        const Box& b = o.visit.last;
        const Box& v = o.speed;
        return {b.x + v.x * dt, b.y + v.y * dt, std::max(1.f, b.w + v.w * dt), std::max(1.f, b.h + v.h * dt)};
    }

    void update(Open& o, uint64_t pts, const Tracked& t) {
        if (const auto dt = static_cast<float>(pts - o.visit.last_pts); dt > 0) {
            const float k = o.visit.last_pts == o.visit.first_pts ? 1 : 1 - std::exp(-dt / kSettle);
            const Box& b = o.visit.last;
            Box& v = o.speed;
            v = {v.x + k * ((t.box.x - b.x) / dt - v.x), v.y + k * ((t.box.y - b.y) / dt - v.y),
                 v.w + k * ((t.box.w - b.w) / dt - v.w), v.h + k * ((t.box.h - b.h) / dt - v.h)};
        }
        Visit& v = o.visit;
        v.last_pts = pts;
        v.last = t.box;
        if (t.track_id > 0) v.track_id = t.track_id;
        ++v.boxes;
        if (iou(o.resting, t.box) < kStill) {
            o.resting = t.box;
            o.resting_since = pts;
            o.counted = 0;
        }
        const uint64_t still = pts - o.resting_since;
        const bool stands = still >= kStands;
        if (v.at_parked_spot) {
            if (stands && in_place(t.box, o.spot) && area(t.box) > area(o.spot)) o.spot = t.box;   // more of it shows now
            const bool left = (share_inside(t.box, o.spot) < kLeftSpot && !in_place(t.box, o.spot)) || area(t.box) < kFarSmaller * area(o.spot);
            if (left && !v.moved) o.left_pts = pts;
            // Or a passing car took over its number: only an empty place is forgotten.
            if (Spot* s = spot_of(o.spot)) {
                if (left && !v.moved) {
                    // One that never stood there was only passing through: a queue may have
                    // stood here. It says nothing about the place.
                    if (o.stood) s->left = true;
                    else if (s->seen == o.given_pts) {
                        s->seen = o.seen_before;
                        s->still -= std::min(s->still, o.given);
                    }
                }
                else if (!v.moved && in_place(t.box, s->box)) {
                    if (area(o.spot) > area(s->box)) s->box = o.spot;
                    if (s->seen != o.given_pts) o.seen_before = s->seen;
                    s->seen = o.given_pts = pts;
                    s->still += still - o.counted;
                    o.given += still - o.counted;
                    s->left = false;
                    o.counted = still;
                    o.stood = o.stood || stands;
                    if (stands) s->stood = pts;
                }
            }
            v.moved = v.moved || left;
            return;
        }
        const float shift = std::hypot((t.box.x + t.box.w / 2) - (v.first.x + v.first.w / 2),
                                       (t.box.y + t.box.h / 2) - (v.first.y + v.first.h / 2));
        const float grew = t.box.h / v.first.h;
        const bool was_moved = v.moved;
        // Half hidden by passing traffic is not moving: what shows is still in the same place.
        const bool stays = in_place(t.box, o.spot) && grew > .5f && grew < 2;
        if (stands && stays && area(t.box) > area(o.spot)) o.spot = t.box;
        v.moved = v.moved || (!stays && (shift > t.box.w / 2 || grew > 1.25f || grew < .8f));
        // Kept up to date while it stands there: the tracker may find it again, under
        // another number, before this visit is over.
        if (v.moved && !was_moved) {
            // Cars waiting or starting at one place are not parked there: take their time back.
            // One that stood there for long leaves an empty place.
            if (Spot* s = spot_of(v.first)) {
                if (o.given >= kStillToPark) s->left = true;
                else s->still -= std::min(s->still, o.given);
            }
            o.counted = 0;
        } else if (!v.moved || still >= kStillToPark) {
            forget_spots(pts);
            Spot* s = spot_of(t.box);
            if (!s) s = &spots_.emplace_back(Spot{t.box, pts, 0});
            if (stands && (!s->proven || area(t.box) > area(s->box))) s->box = t.box;
            s->proven = s->proven || stands;
            s->seen = pts;
            if (stands) s->stood = pts;
            s->still += still - o.counted;
            o.given += still - o.counted;
            o.counted = still;
        }
    }

    // Only a vehicle that was going somewhere, however slowly, can be behind
    // something and come out ahead.
    static bool may_be_hidden(const Open& o) {
        const Visit& v = o.visit;
        return v.moved || (!v.at_parked_spot && std::hypot(centre_x(v.last) - centre_x(v.first), centre_y(v.last) - centre_y(v.first)) > kCreeps * v.last.w);
    }

    // Visits that began ahead of where another vanished, going the same way, are
    // the rest of it. Both ends can show at once on either side of a thin pole.
    void join(uint64_t pts) {
        for (auto part = open_.begin(); part != open_.end(); ++part) {
            const Visit& b = part->visit;
            if (b.last_pts != pts || pts < b.first_pts + kProven || pts > b.first_pts + kLongest || part->joined || b.at_parked_spot) continue;
            auto best = open_.end();
            for (auto o = open_.begin(); o != open_.end(); ++o) {
                const Visit& a = o->visit;
                if (o == part || !may_be_hidden(*o) || pts < a.last_pts + kVanished || a.first_pts >= b.first_pts) continue;
                if (a.last_pts > b.first_pts + kGone || b.first_pts > a.last_pts + kLongest || !continues(a, b)) continue;
                if (best == open_.end() || a.last_pts < best->visit.last_pts) best = o;   // first in, first out
            }
            if (best == open_.end()) continue;
            joined_.emplace_back(b, best->visit.id);
            for (auto& h : history_)
                for (auto& [id, box] : h.items)
                    if (id == b.id) id = best->visit.id;
            Visit whole = best->visit;
            whole.last = b.last;
            whole.last_pts = b.last_pts;
            whole.track_id = b.track_id;
            whole.boxes += b.boxes;
            part->visit = std::move(whole);
            part->joined = true;
            open_.erase(best);   // a list: `part` stays good
        }
    }

    static bool continues(const Visit& a, const Visit& b) {
        const float ax = centre_x(a.last) - centre_x(a.first), ay = centre_y(a.last) - centre_y(a.first), along = std::hypot(ax, ay);
        const float gx = centre_x(b.first) - centre_x(a.last), gy = centre_y(b.first) - centre_y(a.last), gap = std::hypot(gx, gy);
        const float bx = centre_x(b.last) - centre_x(b.first), by = centre_y(b.last) - centre_y(b.first);
        const float taller = std::max(a.last.h, b.first.h) / std::min(a.last.h, b.first.h);
        // Of a car half behind the pole only the height is whole.
        return gap <= kReach * std::max({a.last.w, a.last.h, b.first.w, b.first.h}) && gx * ax + gy * ay >= kAhead * gap * along &&
               bx * ax + by * ay > 0 && taller <= kHeights;
    }

    void close(Open& o) {
        // A car still stands there: what left was one passing in front of it.
        if (const Spot* s = o.visit.at_parked_spot && o.visit.moved ? spot_of(o.spot) : nullptr; s && s->stood > o.left_pts) o.visit.moved = false;
        ended_.push_back(o.visit);
    }

    // The place `box` is at. Of several, the one that shows the most of the car.
    Spot* spot_of(const Box& box, bool parked_only = false) {
        Spot* best = nullptr;
        for (auto& s : spots_)
            if ((s.parked() || !parked_only) && (iou(s.box, box) >= kSameSpot || (s.proven && in_place(box, s.box))) && (!best || area(s.box) > area(best->box))) best = &s;
        return best;
    }

    static float centre_x(const Box& b) { return b.x + b.w / 2; }
    static float centre_y(const Box& b) { return b.y + b.h / 2; }
    static float area(const Box& b) { return b.w * b.h; }

    // Part of what stood there, or more of it than was seen before.
    static bool in_place(const Box& box, const Box& spot) {
        return share_inside(box, spot) >= kInSpot || (share_inside(spot, box) >= kInSpot && area(box) < kMoreShows * area(spot) && box.h < 2 * spot.h);
    }

    void forget_spots(uint64_t now) {
        // A spot from before the clock restarted reads as "in the future": keep it.
        spots_.erase(std::remove_if(spots_.begin(), spots_.end(),
                                    [&](const Spot& s) { return now > s.seen + s.life(); }),
                     spots_.end());
    }

    // Open, or closed but not taken yet: late frames still belong to it.
    const Visit* find(uint64_t id) const {
        for (const auto& o : open_)
            if (o.visit.id == id) return &o.visit;
        for (const auto& v : ended_)
            if (v.id == id) return &v;
        return nullptr;
    }

    const bool by_number_;
    std::mutex mutex_;
    std::list<Open> open_;
    std::deque<Boxes> history_;    // oldest first
    std::vector<Visit> ended_;
    std::vector<std::pair<Visit, uint64_t>> joined_;
    std::vector<Spot> spots_;
    uint64_t newest_box_ = 0, newest_frame_ = 0, last_id_ = 0;
};

}  // namespace zm::lpr
