// Which detections are not certain enough to raise an alarm.
//
// A detector now and then reports something that isn't there. Some of it shows up
// in a single picture. Some of it, such as a parked car far away, comes back in the
// same place whenever something else moves. So an object counts once it has been found
// in a few looks at the picture and has moved. A person also counts without moving, once
// they have been there for a few seconds: missing somebody is worse than a false alarm.
// Where a car is parked, a box that jumps is not yet a car that moves: the detector takes
// its neighbour, or a part of it, for the same car. There it has to go on the same way.
// Until then the detections are marked `tentative` and raise no alarm. Something very
// small in the picture never counts, except a person who has moved: up close, the
// detector takes a post for one.
//
// Header-only and free of backend types so it can be unit tested on any machine.
#pragma once

#include "still_objects.hpp"   // Box, iou, same_thing

#include <algorithm>
#include <cmath>
#include <string>
#include <tuple>
#include <vector>

namespace zm::gate {

class ConfirmObjects {
public:
    // `looks`: in how many looks an object must have been found. 1 marks nothing.
    // `period_s`: seconds between looks when the analysis rate is limited.
    explicit ConfirmObjects(int looks = 1, double period_s = 0)
        : looks_(looks), forget_(std::max(10.0, 2.5 * period_s)) {}

    bool on() const { return looks_ > 1; }

    // The picture has another size now: nothing is where it was.
    void start_over() {
        things_.clear();
        stood_.clear();
        parked_.clear();
    }

    // One look at time `t` found `boxes`, `kinds[i]` naming boxes[i]. Returns which of
    // them don't count yet. Give it the looks that found nothing too. `pixel`: the size
    // of one pixel of the detector's input, in the units of the boxes. `still[i]`:
    // boxes[i] raises no alarm anyway, so nobody has to look again for it. `parts`: the
    // parts of the picture this look was at; none = all of it. `side`: the picture's
    // shorter side, to know what is very small in it; 0 = nothing is.
    std::vector<bool> tentative(double t, const std::vector<Box>& boxes, const std::vector<std::string>& kinds,
                                float pixel, const std::vector<bool>& still = {}, const std::vector<Box>& parts = {}, float side = 0) {
        std::vector<bool> out(boxes.size(), false);
        if (!on()) return out;
        const double before = clock_.now();
        if (!clock_.tick(t)) {   // a looping file, or the camera reconnected
            forget([](const Thing&) { return true; });
            for (Place& s : stood_) s.last = clock_.now();
            for (Place& p : parked_) p.last = clock_.now();
        }
        t = clock_.now();
        // The gate was shut before some looks. The time between looks is that of the others.
        const double gap = t - before, usual = std::min(gap, gap_);
        gap_ = gap;
        pace_ = std::min(gap, 1.05 * pace_);
        const float reach = std::clamp(kSpeed * static_cast<float>(usual), kReach, kFarthest);
        forget([&](const Thing& o) { return t - o.last > forget_; });
        for (auto* places : {&stood_, &parked_})
            places->erase(std::remove_if(places->begin(), places->end(), [t](const Place& p) { return t - p.last > kStoodFor; }), places->end());

        // The closest pairs first, each box and each thing once.
        std::vector<std::tuple<float, size_t, size_t>> pairs;
        for (size_t i = 0; i < boxes.size(); ++i)
            for (size_t k = 0; k < things_.size(); ++k)
                if (const float d = apart(things_[k].box, boxes[i]); d <= reach && things_[k].kind == same_thing(kinds[i]))
                    pairs.emplace_back(d, i, k);
        std::sort(pairs.begin(), pairs.end());
        std::vector<Thing*> found(boxes.size(), nullptr);
        std::vector<bool> taken(things_.size(), false);
        for (const auto& [d, i, k] : pairs)
            if (!found[i] && !taken[k]) {
                found[i] = &things_[k];
                taken[k] = true;
            }
        for (size_t k = 0; k < things_.size(); ++k)
            if (!taken[k] && part_of(things_[k].box, parts)) {
                ++things_[k].looks;
                ++things_[k].missed;
            }

        std::vector<Thing> fresh;
        for (size_t i = 0; i < boxes.size(); ++i) {
            Thing& o = found[i] ? *found[i] : fresh.emplace_back(Thing{same_thing(kinds[i]), boxes[i], boxes[i], {}, t, t});
            o.before[0] = o.before[1];
            o.before[1] = {o.box, o.last};
            o.box = boxes[i];
            o.last = t;
            o.missed = 0;
            o.still = i < still.size() && still[i];
            o.small = std::max(o.box.w, o.box.h) < kSmall * side;
            if (const Box* p = part_of(o.box, parts)) o.part = *p;
            if (!o.moved && is_away(o.home, o.box, pixel)) step(o, pixel);
            ++o.looks;
            ++o.found;
            const float share = 1.0f / static_cast<float>(++o.found_home);
            o.home.x += share * (o.box.x - o.home.x);
            o.home.y += share * (o.box.y - o.home.y);
            o.home.w += share * (o.box.w - o.home.w);
            o.home.h += share * (o.box.h - o.home.h);
            if (!o.moved && o.found_home >= looks_) park(o);
            o.had_its_turn = stood_there(o);
            if (o.found >= looks_ && !o.sure && (!o.small || (o.kind == "person" && o.moved)))
                o.sure = o.moved ? 3 * o.found >= o.looks
                                 : o.kind == "person" && t - o.first >= kStands && 2 * o.found >= o.looks && !o.had_its_turn;
            out[i] = !o.sure;
        }
        things_.insert(things_.end(), fresh.begin(), fresh.end());
        // Somebody who stands there and isn't found for a while is still the same one.
        forget([](const Thing& o) { return o.missed > kMisses && !(o.sure && !o.moved); });
        return out;
    }

    // Something was just found that isn't sure yet. With nothing moving any more nobody
    // would look again, and it never would be.
    bool wants_another_look() const {
        return std::any_of(things_.begin(), things_.end(), [this](const Thing& o) { return unsure(o); });
    }

    // Where to look for it: the parts of the picture it was found in, without those that
    // `parts` has already. One without a size is all of it.
    std::vector<Box> look_again(const std::vector<Box>& parts = {}) const {
        std::vector<Box> out;
        for (const Thing& o : things_)
            if (unsure(o) && (parts.empty() || !part_of(o.box, parts)) && (out.empty() || !part_of(o.box, out))) out.push_back(o.part);
        return out;
    }

private:
    struct Seen { Box box; double at = -1e18; };
    struct Thing {
        std::string kind;
        Box home;             // where it has been since it was last somewhere else, on average
        Box box;              // where it was last seen
        Box part;             // of the picture, that it was found in
        double first = 0;     // seen
        double since = 0;     // at `home`
        double last = 0;
        int found = 0;        // in this many looks
        int found_home = 0;   // of them at `home`
        int looks = 0;        // of this many at where it is
        int missed = 0;       // looks since
        bool moved = false;
        bool still = false;
        bool small = false;   // when last seen
        bool sure = false;    // it counts
        bool had_its_turn = false;   // see stood_
        Seen before[2] = {};         // the last two times it was found
        std::vector<Box> been{};     // its homes before this one
        float way[4] = {};           // how far each edge went when it last left one
    };
    struct Place { std::string kind; Box home; double last; };

    static constexpr float kReach = 1.5f;       // how far it can go between looks, in its own sizes
    static constexpr float kSpeed = 5;          // or this far in a second
    static constexpr float kFarthest = 3;       // but no further
    static constexpr float kGrows = 0.5f;       // when it went further than kReach
    static constexpr float kAwayPixels = 2;     // an edge has moved when it went this far
    static constexpr float kAwayShare = 0.05f;  // and this share of the object's size
    static constexpr int kMisses = 5;           // looks in a row without it that end it; see forget_ too
    static constexpr double kStands = 3;        // seconds until somebody who stands there counts; the pre-roll is 5
    static constexpr double kAsks = 5;          // seconds after which nobody looks again just for them
    static constexpr float kSmall = 1.0f / 36;  // of `side`: 30 pixels in 1080p
    static constexpr float kSamePlace = 0.6f;   // overlap
    static constexpr double kStoodFor = 600;    // seconds without a find there that forget the place
    static constexpr double kNextStep = 2;      // seconds until something that really moves goes on
    static constexpr float kCreeps = 0.1f;      // detector pixels from one look to the next that are no accident twice
    static constexpr double kFewLooks = 0.35;   // seconds between looks that leave no time to see it go on
    static constexpr float kNextToIt = 0.5f;    // covered: a parked car, or a part of it
    static constexpr float kItsPlace = 0.8f;    // covered: the same car
    static constexpr size_t kHomes = 16;        // of one thing

    bool unsure(const Thing& o) const {
        return !o.sure && !o.still && (!o.small || o.kind == "person") && (o.found < looks_ || (o.kind == "person" && !o.had_its_turn && clock_.now() - o.first < kAsks));
    }
    // What the detector takes for a person and isn't one never moves. When it comes and
    // goes, one alarm for it is enough. Somebody who walks up to the same place moves, and
    // somebody who works there is still there each time the detector looks.
    bool stood_there(const Thing& o) {
        for (Place& s : stood_)
            if (o.kind == "person" && iou(s.home, o.home) >= kSamePlace) {
                s.last = clock_.now();
                return true;
            }
        return false;
    }
    // It isn't at `home` any more. Has it moved, or was that another parked car?
    void step(Thing& o, float pixel) {
        const float way[4] = {o.box.x - o.home.x, o.box.y - o.home.y, o.box.x + o.box.w - o.home.x - o.home.w, o.box.y + o.box.h - o.home.y - o.home.h};
        if (looks_ < 3 || o.kind == "person" || pace_ > kFewLooks || !(is_parked(o.kind, o.home) || is_parked(o.kind, o.box))) {
            o.moved = true;
        } else {
            float same_way = 0;   // as the last time
            for (int k = 0; k < 4; ++k) same_way += way[k] * o.way[k];
            const bool back = std::any_of(o.been.begin(), o.been.end(), [&](const Box& b) { return !is_away(b, o.box, pixel); });
            o.moved = !back && ((same_way > 0 && clock_.now() - o.since < kNextStep) || went_steadily(o, way, kCreeps * pixel));
            for (int k = 0; k < 4; ++k) o.way[k] = back ? 0 : way[k];
        }
        if (o.been.size() == kHomes) o.been.erase(o.been.begin());
        o.been.push_back(o.home);
        if (!o.moved) {
            o.home = o.box;
            o.found_home = 0;
            o.since = clock_.now();
            return;
        }
        // It was only waiting there. That says nothing about the next one.
        const auto was_its = [&](const Place& p) {
            return p.kind == o.kind && std::any_of(o.been.begin(), o.been.end(), [&](const Box& b) { return covers(p.home, b) >= kItsPlace; });
        };
        parked_.erase(std::remove_if(parked_.begin(), parked_.end(), was_its), parked_.end());
    }
    // Slower than a step from look to look: both edges went that way in the last two of them.
    bool went_steadily(const Thing& o, const float (&way)[4], float least) const {
        if (clock_.now() - o.before[0].at >= kNextStep) return false;
        const bool up = std::min(std::abs(way[1]), std::abs(way[3])) >= std::min(std::abs(way[0]), std::abs(way[2]));   // or down
        const auto went = [&](const Box& a, const Box& b) {
            const float first = up ? b.y - a.y : b.x - a.x, second = up ? b.y + b.h - a.y - a.h : b.x + b.w - a.x - a.w;
            return std::copysign(1.0f, way[up]) * first >= least && std::copysign(1.0f, way[2 + up]) * second >= least;
        };
        return went(o.before[0].box, o.before[1].box) && went(o.before[1].box, o.box);
    }
    void park(const Thing& o) {
        if (o.kind == "person") return;
        bool known = false;
        for (Place& p : parked_)
            if (p.kind == o.kind && iou(p.home, o.home) >= kSamePlace) {
                p.last = clock_.now();
                known = true;
            }
        if (!known) parked_.push_back({o.kind, o.home, clock_.now()});
    }
    bool is_parked(const std::string& kind, const Box& b) const {
        return std::any_of(parked_.begin(), parked_.end(), [&](const Place& p) { return p.kind == kind && covers(p.home, b) >= kNextToIt; });
    }
    // The share of the smaller one that the other covers.
    static float covers(const Box& a, const Box& b) {
        const float w = std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x), h = std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y);
        return w > 0 && h > 0 ? w * h / std::min(a.w * a.h, b.w * b.h) : 0;
    }
    template <class F>
    void forget(F which) {
        for (const Thing& o : things_)
            if (which(o) && o.sure && !o.moved && o.missed > kMisses) stood_.push_back({o.kind, o.home, o.last});
        things_.erase(std::remove_if(things_.begin(), things_.end(), which), things_.end());
    }

    // The part that has the middle of the box, or a whole picture; null if there is none.
    static const Box* part_of(const Box& b, const std::vector<Box>& parts) {
        static const Box whole{};
        const float x = b.x + b.w / 2, y = b.y + b.h / 2;
        for (const Box& p : parts)
            if (p.w <= 0 || (x >= p.x && x < p.x + p.w && y >= p.y && y < p.y + p.h)) return &p;
        return parts.empty() ? &whole : nullptr;
    }

    // Both sides must have moved, or top and bottom. When the detector is wrong about
    // something small, one edge is off. When the picture it got ended in the middle of an
    // object, that edge is, and often one next to it.
    static bool is_away(const Box& home, const Box& b, float pixel) {
        const float limit = std::max(kAwayPixels * pixel, kAwayShare * std::max(home.w, home.h));
        const auto off = [limit](float from, float to) { return std::abs(to - from) > limit; };
        return (off(home.x, b.x) && off(home.x + home.w, b.x + b.w)) || (off(home.y, b.y) && off(home.y + home.h, b.y + b.h));
    }

    // How far apart in place or size, in sizes of the smaller one. Two looks a second at
    // someone running find boxes that don't touch. Far away, only something of about the same
    // size is the same thing.
    static float apart(const Box& a, const Box& b) {
        const float size = std::min(std::max(a.w, a.h), std::max(b.w, b.h));
        const float dx = a.x + a.w / 2 - b.x - b.w / 2, dy = a.y + a.h / 2 - b.y - b.h / 2;
        const float gone = std::hypot(dx, dy), grown = std::max(std::abs(a.w - b.w), std::abs(a.h - b.h));
        const float most = gone > kReach * size ? kGrows : kReach;
        return size > 0 && grown <= most * size ? std::max(gone, grown) / size : 1e9f;
    }

    int looks_;
    double forget_;   // seconds without it that end it in any case
    LookClock clock_;
    double gap_ = 1e18;   // between the last two looks
    double pace_ = 1e18;  // between looks while there are any: pauses hardly count
    std::vector<Thing> things_;
    std::vector<Place> stood_;    // where somebody counted for standing there, was never seen to move, and was gone
    std::vector<Place> parked_;   // where a vehicle was found again and again without moving
};

}  // namespace zm::gate
