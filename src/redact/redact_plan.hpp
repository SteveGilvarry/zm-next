// What to cover on each frame of a recording, from what the detectors found in
// all of it. Plain maths, no video: see zm-redact.cpp for the passes over the file.
//
// A frame where someone shows is the failure that matters. So every rule here
// covers too much rather than too little: single weak detections are covered,
// a track is covered before its first box and after its last, gaps are filled,
// and boxes are padded. Someone is left visible only where the caller named
// that track and nothing else that must be hidden is in the way.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace zm::redact {

struct Box {
    float x = 0, y = 0, w = 0, h = 0;
    float right() const { return x + w; }
    float bottom() const { return y + h; }
    float area() const { return w * h; }
};

inline Box hull(const Box& a, const Box& b) {
    const float x = std::min(a.x, b.x), y = std::min(a.y, b.y);
    return {x, y, std::max(a.right(), b.right()) - x, std::max(a.bottom(), b.bottom()) - y};
}
inline float overlap(const Box& a, const Box& b) {
    const float w = std::min(a.right(), b.right()) - std::max(a.x, b.x);
    const float h = std::min(a.bottom(), b.bottom()) - std::max(a.y, b.y);
    return w > 0 && h > 0 ? w * h : 0;
}
// What is left of `a` outside `hole`.
inline std::vector<Box> without(const Box& a, const Box& hole) {
    const float x0 = std::max(a.x, hole.x), y0 = std::max(a.y, hole.y);
    const float x1 = std::min(a.right(), hole.right()), y1 = std::min(a.bottom(), hole.bottom());
    if (x1 <= x0 || y1 <= y0) return {a};
    std::vector<Box> left;
    if (y0 > a.y) left.push_back({a.x, a.y, a.w, y0 - a.y});
    if (y1 < a.bottom()) left.push_back({a.x, y1, a.w, a.bottom() - y1});
    if (x0 > a.x) left.push_back({a.x, y0, x0 - a.x, y1 - y0});
    if (x1 < a.right()) left.push_back({x1, y0, a.right() - x1, y1 - y0});
    return left;
}
inline float iou(const Box& a, const Box& b) {
    const float in = overlap(a, b), all = a.area() + b.area() - in;
    return all > 0 ? in / all : 0;
}
inline Box between(const Box& a, const Box& b, float t) {
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.w + (b.w - a.w) * t, a.h + (b.h - a.h) * t};
}
inline float distance(const Box& a, const Box& b) {
    return std::hypot(a.x + a.w / 2 - b.x - b.w / 2, a.y + a.h / 2 - b.y - b.h / 2);
}

// A cycle is anything people ride on rather than in.
enum class Kind { Person, Vehicle, Cycle, Face, Plate };

// One box a detector found. `track` is the tracker's id, 0 for a box it has not
// joined to others.
struct Look {
    int frame = 0;
    Kind kind = Kind::Person;
    int track = 0;
    Box box;
    float score = 0;
    // Set by number_tracks():
    int number = 0;   // what a person calls this, 0 for none
    int owner = 0;    // `track`, or the track this box leads into or out of
};

// Everything the first pass learned.
struct Scan {
    int width = 0, height = 0;
    std::vector<int64_t> times;   // of each frame, microseconds, rising
    std::vector<bool> checked;    // every detector needed has looked at the frame
    std::vector<Look> looks;      // by frame
    double seconds(int a, int b) const { return static_cast<double>(times[b] - times[a]) / 1e6; }
};

// How each kind of detector's scores are read. The same number means different
// things: D-FINE gives hundreds of guesses at 0.1, where YOLO26 gives a few people it
// can hardly see. docs/Redacted_Export.md says how these were measured.
struct Scores {
    float floor;    // the lowest that counts
    float named;    // a track that never reached this gets no number
    float sure;     // see Rules::kept_score
    float track;    // the tracker starts a new track from this up
};
inline Scores scores_of(const std::string& model_format) {
    if (model_format == "d_fine") return {0.25f, 0.45f, 0.50f, 0.45f};
    if (model_format == "rf_detr") return {0.25f, 0.40f, 0.55f, 0.40f};
    if (model_format == "yolox") return {0.05f, 0.30f, 0.50f, 0.35f};
    return {0.10f, 0.30f, 0.50f, 0.35f};
}

struct Rules {
    // Seconds covered before a track's first box and after its last. Someone who
    // is lost at the picture's edge has left. Anywhere else they are probably
    // still there: behind something, or too small to find.
    double extend = 5.0;
    double extend_edge = 2.0;
    double extend_brief = 2.0;   // for something seen only a few times
    double extend_moving = 1.5;  // no longer than this does it go on at the same speed
    float spread = 0.2f;         // a person can turn: this share of their height wider each second, on both sides
    double bridge = 4.0;         // gaps up to this long are filled
    double bridge_still = 60.0;  // and up to this long where it is found again in the same place
    double jitter = 0.4;         // each box also covers where it was this long before and after
    float pad = 0.15f;           // of the box, on every side
    float pad_least = 0.004f;    // of the picture's height
    double number_gap = 0.7;     // a track not seen for this long gets a new number
    double number_least = 0.4;   // a shorter track gets none
    float number_score = 0.3f;   // nor does one the detector was never surer of
    float kept_score = 0.5f;     // a weaker box on a kept track does not hold off a guess: it can be two people
};

struct Track {
    int number = 0;
    Kind kind = Kind::Person;
    int first = 0, last = 0;   // frames
    std::vector<int> looks;    // indexes into Scan::looks
};

struct Cover {
    bool all = false;
    std::vector<Box> boxes;
};

struct Choice {
    bool people = false, faces = false, plates = false, vehicles = false;
    // No plate detector ran: hide the whole vehicle instead of its plate.
    bool plates_by_vehicle = false;
    // People in and on vehicles. Detectors rarely see a driver, so with people or
    // faces covered, the windows of a vehicle that moves are covered too.
    bool occupants = true;
    std::set<int> keep;        // track numbers left visible
};

// Give each person and vehicle a number that is safe to keep visible: one
// number is one thing. Where the tracker may have gone from one person to
// another (it lost sight for a while, or two crossed) the number ends, and a
// new one starts after. While two cross neither has a number, so both are
// covered whatever is kept.
inline std::vector<Track> number_tracks(Scan& scan, const Rules& rules) {
    std::map<std::pair<Kind, int>, std::vector<int>> by_id;
    std::map<int, std::vector<int>> by_frame;
    for (int i = 0; i < static_cast<int>(scan.looks.size()); ++i) {
        Look& l = scan.looks[i];
        l.number = 0;
        l.owner = l.track;
        if (l.kind == Kind::Face || l.kind == Kind::Plate) continue;
        by_frame[l.frame].push_back(i);
        if (l.track > 0) by_id[{l.kind, l.track}].push_back(i);
    }
    const auto crosses = [&](const Look& l) {
        for (const int j : by_frame[l.frame]) {
            const Look& o = scan.looks[j];
            if (&o == &l || o.kind != l.kind) continue;
            const float small = std::min(o.box.area(), l.box.area()), large = std::max(o.box.area(), l.box.area());
            if (overlap(o.box, l.box) <= 0.5f * small) continue;
            // An unjoined box over the same place is a second look at the same
            // thing, and a small one inside it is part of it.
            if (o.track == 0 && (iou(o.box, l.box) > 0.7f || small < 0.6f * large)) continue;
            return true;
        }
        return false;
    };

    std::vector<Track> tracks;
    for (const auto& [id, looks] : by_id) {
        std::vector<bool> crossing;
        for (const int i : looks) crossing.push_back(crosses(scan.looks[i]));
        Track t;
        const auto end = [&] {
            float best = 0;
            for (const int i : t.looks) best = std::max(best, scan.looks[i].score);
            if (!t.looks.empty() && best >= rules.number_score &&
                scan.seconds(t.first, t.last) >= rules.number_least) {
                t.kind = id.first;
                tracks.push_back(t);
            }
            t = {};
        };
        int last_crossing = -1;
        for (size_t n = 0; n < looks.size(); ++n) {
            const Look& l = scan.looks[looks[n]];
            if (crossing[n]) {
                end();
                last_crossing = l.frame;
                continue;
            }
            if (last_crossing >= 0 && scan.seconds(last_crossing, l.frame) < 0.3) continue;
            if (!t.looks.empty() && scan.seconds(t.last, l.frame) > rules.number_gap) end();
            if (t.looks.empty()) t.first = l.frame;
            t.last = l.frame;
            t.looks.push_back(looks[n]);
        }
        end();
    }
    std::sort(tracks.begin(), tracks.end(), [&](const Track& a, const Track& b) {
        return std::make_pair(a.first, a.looks[0]) < std::make_pair(b.first, b.looks[0]);
    });
    for (size_t i = 0; i < tracks.size(); ++i) {
        tracks[i].number = static_cast<int>(i) + 1;
        for (const int l : tracks[i].looks) scan.looks[l].number = tracks[i].number;
    }
    // A tracker needs a few boxes before it calls something a track, and drops
    // weak ones at the end. Those belong to it when nothing else is there.
    for (const auto& [id, looks] : by_id) {
        for (const int step : {-1, 1}) {
            const Look* at = &scan.looks[step < 0 ? looks.front() : looks.back()];
            for (int f = at->frame + step; f >= 0 && f < static_cast<int>(scan.times.size()); f += step) {
                if (std::abs(scan.seconds(at->frame, f)) > 0.5) break;
                Look* next = nullptr;
                bool alone = true;
                if (const auto here = by_frame.find(f); here != by_frame.end())
                    for (const int j : here->second) {
                        Look& o = scan.looks[j];
                        if (o.kind != at->kind || overlap(o.box, at->box) <= 0) continue;
                        if (next || o.owner != 0 || iou(o.box, at->box) < 0.5f) alone = false;
                        next = &o;
                    }
                if (!alone) break;
                if (!next) continue;
                next->owner = id.second;
                next->number = at->number;
                at = next;
            }
        }
    }
    return tracks;
}

namespace detail {

// One thing through time: boxes in frame order.
struct Chain {
    struct At {
        int frame;
        Box box;
        bool keep;
    };
    std::vector<At> at;
    bool brief = false;
};

// Join the boxes the tracker did not (a weak detection, a face, a plate) to the
// nearest one a moment before.
inline std::vector<Chain> join_loose(const Scan& scan, const std::vector<std::pair<const Look*, bool>>& looks) {
    std::vector<Chain> done, open;
    for (const auto& [l, keep] : looks) {
        for (size_t i = 0; i < open.size();) {
            if (scan.seconds(open[i].at.back().frame, l->frame) <= 0.5) { ++i; continue; }
            done.push_back(std::move(open[i]));
            open.erase(open.begin() + static_cast<std::ptrdiff_t>(i));
        }
        Chain* best = nullptr;
        float nearest = 0;
        for (auto& c : open) {
            const Box& b = c.at.back().box;
            const float d = distance(b, l->box);
            if (c.at.back().frame == l->frame || d > std::max({b.w, b.h, l->box.w, l->box.h})) continue;
            if (!best || d < nearest) { best = &c; nearest = d; }
        }
        if (!best) best = &open.emplace_back();
        best->at.push_back({l->frame, l->box, keep});
    }
    for (auto& c : open) done.push_back(std::move(c));
    for (auto& c : done) c.brief = c.at.size() < 5;
    return done;
}

// How a chain moves at one of its ends, in pixels a second.
inline std::pair<float, float> speed(const Scan& scan, const Chain& c, bool at_end) {
    const auto& ref = at_end ? c.at.back() : c.at.front();
    for (size_t n = 1; n < c.at.size(); ++n) {
        const auto& other = at_end ? c.at[c.at.size() - 1 - n] : c.at[n];
        const double dt = std::abs(scan.seconds(other.frame, ref.frame));
        if (dt < 0.4) continue;
        const float t = static_cast<float>(dt);
        return {(ref.box.x + ref.box.w / 2 - other.box.x - other.box.w / 2) / t,
                (ref.box.y + ref.box.h / 2 - other.box.y - other.box.h / 2) / t};
    }
    return {0, 0};
}

// The part of a person's box that holds the head. Someone standing is narrow
// and the head is near the top. The wider the box, the less it says where the
// head is: sitting, bending, or cut off by the picture's edge.
inline Box head_of(const Box& b) {
    Box head = b;
    head.h = b.h * std::clamp(0.9f * b.w / std::max(1.f, b.h), 0.3f, 1.f);
    return head;
}

// Where the people of a vehicle are: behind the windows, or on top of a cycle.
inline Box occupants_of(const Box& b, Kind kind) {
    if (kind == Kind::Cycle) return {b.x, b.y - b.h, b.w, 2 * b.h};
    return {b.x, b.y, b.w, 0.65f * b.h};
}

// Whether it goes anywhere: half its own width or more.
inline bool moves(const Chain& c) {
    for (const auto& a : c.at)
        if (distance(a.box, c.at.front().box) > 0.5f * std::max(a.box.w, c.at.front().box.w)) return true;
    return false;
}

}  // namespace detail

// What to cover on each frame. number_tracks() has run on `scan`.
inline std::vector<Cover> plan_cover(const Scan& scan, const Choice& choice, const Rules& rules) {
    using detail::Chain;
    const int frames = static_cast<int>(scan.times.size());
    std::vector<Cover> out(frames);
    for (int f = 0; f < frames; ++f) out[f].all = !scan.checked[f];

    const bool body = choice.people, head = choice.faces && !choice.people;
    const bool whole_vehicle = choice.vehicles || (choice.plates && choice.plates_by_vehicle);
    const bool occupants = choice.occupants && (choice.people || choice.faces);
    const auto wanted = [&](Kind k) {
        switch (k) {
            case Kind::Person:  return body || head;
            case Kind::Face:    return choice.people || choice.faces;
            case Kind::Vehicle:
            case Kind::Cycle:   return whole_vehicle || occupants;
            default:            return choice.plates;
        }
    };
    std::map<int, std::vector<const Look*>> by_frame;
    for (const auto& l : scan.looks) by_frame[l.frame].push_back(&l);
    const auto kept_number = [&](const Look& l) { return l.number > 0 && choice.keep.count(l.number) > 0; };
    const auto keeps = [&](const Look& l) {
        if (choice.keep.empty()) return false;
        if (l.number > 0) return choice.keep.count(l.number) > 0;
        if (l.owner > 0) return false;
        const bool part = l.kind == Kind::Face || l.kind == Kind::Plate;
        const Kind owner = l.kind == Kind::Face ? Kind::Person : l.kind == Kind::Plate ? Kind::Vehicle : l.kind;
        bool mine = false;
        for (const Look* o : by_frame[l.frame]) {
            const bool ride = owner == Kind::Vehicle && o->kind == Kind::Cycle;
            if ((o->kind != owner && !ride) || o == &l || (o->owner == 0 && !part)) continue;
            // A second box on the kept person, or the kept person's own face.
            const bool on = part ? overlap(o->box, l.box) > 0.5f * l.box.area() : iou(o->box, l.box) > 0.7f;
            if (!on) continue;
            if (!kept_number(*o)) return false;   // someone else's as much as theirs
            mine = true;
        }
        return mine;
    };

    // Where the detector is sure of a kept one. That someone else may be there,
    // going by where they were before or after, does not hide these: the detector
    // looked and saw only the kept one. It does if the other was last seen touching
    // them, as they may be half behind.
    std::vector<std::vector<Box>> kept(frames);
    for (const auto& l : scan.looks)
        if (kept_number(l) && l.score >= rules.kept_score) kept[l.frame].push_back(l.box);

    for (const Kind kind : {Kind::Person, Kind::Vehicle, Kind::Cycle, Kind::Face, Kind::Plate}) {
        if (!wanted(kind)) continue;
        std::vector<Chain> chains;
        std::map<int, Chain> tracked;
        std::vector<std::pair<const Look*, bool>> loose;
        for (const auto& l : scan.looks) {
            if (l.kind != kind) continue;
            if (l.owner <= 0) {
                loose.push_back({&l, keeps(l)});
                continue;
            }
            Chain& c = tracked[l.owner];
            if (!c.at.empty()) {
                const double gap = scan.seconds(c.at.back().frame, l.frame);
                const bool still = iou(c.at.back().box, l.box) > 0.3f;
                if (gap > (still ? rules.bridge_still : rules.bridge)) {
                    chains.push_back(std::move(c));
                    c = {};
                }
            }
            c.at.push_back({l.frame, l.box, keeps(l)});
        }
        for (auto& [id, c] : tracked) chains.push_back(std::move(c));
        for (auto& c : detail::join_loose(scan, loose)) chains.push_back(std::move(c));

        const bool ride = kind == Kind::Vehicle || kind == Kind::Cycle;
        if (ride && !whole_vehicle)
            chains.erase(std::remove_if(chains.begin(), chains.end(), [](const Chain& c) { return !detail::moves(c); }), chains.end());

        const auto put = [&](int frame, Box b, bool guess = false) {
            if (kind == Kind::Person && head) b = detail::head_of(b);
            if (ride && !whole_vehicle) b = detail::occupants_of(b, kind);
            else if (kind == Kind::Cycle && occupants) b = hull(b, detail::occupants_of(b, kind));
            const float least = rules.pad_least * static_cast<float>(scan.height);
            const float px = std::max(least, b.w * rules.pad), py = std::max(least, b.h * rules.pad);
            const float x0 = std::max(0.f, std::floor(b.x - px)), y0 = std::max(0.f, std::floor(b.y - py));
            const float x1 = std::min(static_cast<float>(scan.width), std::ceil(b.right() + px));
            const float y1 = std::min(static_cast<float>(scan.height), std::ceil(b.bottom() + py));
            if (x1 <= x0 || y1 <= y0) return;
            std::vector<Box> left{{x0, y0, x1 - x0, y1 - y0}};
            if (guess)
                for (const Box& k : kept[frame]) {
                    const Box hole{std::ceil(k.x), std::ceil(k.y), std::floor(k.right()) - std::ceil(k.x),
                                   std::floor(k.bottom()) - std::ceil(k.y)};
                    std::vector<Box> next;
                    for (const Box& a : left)
                        for (const Box& piece : without(a, hole)) next.push_back(piece);
                    left = std::move(next);
                }
            out[frame].boxes.insert(out[frame].boxes.end(), left.begin(), left.end());
        };
        const auto touches_kept = [&](const Chain::At& a) {
            return std::any_of(kept[a.frame].begin(), kept[a.frame].end(), [&](const Box& k) { return overlap(k, a.box) > 0; });
        };
        struct At {
            int frame;
            Box box;
            bool guess;
        };
        // Fill the frames strictly between two boxes, `a` before `b`.
        const auto fill = [&](const Chain::At& a, const Chain::At& b, std::vector<At>& to) {
            if (a.keep && b.keep) return;
            const bool guess = !touches_kept(a) && !touches_kept(b);
            for (int f = a.frame + 1; f < b.frame; ++f)
                to.push_back({f, between(a.box, b.box, static_cast<float>(scan.seconds(a.frame, f) /
                                                                          scan.seconds(a.frame, b.frame))), guess});
        };
        for (const Chain& c : chains) {
            std::vector<At> at;
            for (size_t n = 0; n < c.at.size(); ++n) {
                if (n) fill(c.at[n - 1], c.at[n], at);
                if (!c.at[n].keep) at.push_back({c.at[n].frame, c.at[n].box, false});
            }
            for (size_t n = 0; n < at.size(); ++n) {
                Box b = at[n].box;
                for (size_t m = n; m-- > 0 && scan.seconds(at[m].frame, at[n].frame) <= rules.jitter;) b = hull(b, at[m].box);
                for (size_t m = n + 1; m < at.size() && scan.seconds(at[n].frame, at[m].frame) <= rules.jitter; ++m)
                    b = hull(b, at[m].box);
                put(at[n].frame, b, at[n].guess);
            }
            // Before the first look and after the last. Where it was, and where
            // it would be had it moved on as it did.
            for (const bool at_end : {false, true}) {
                const auto& ref = at_end ? c.at.back() : c.at.front();
                if (ref.keep) continue;
                const float near = 0.01f * static_cast<float>(scan.width);
                const bool edge = ref.box.x < near || ref.box.y < near || ref.box.right() > static_cast<float>(scan.width) - near ||
                                  ref.box.bottom() > static_cast<float>(scan.height) - near;
                const double reach = c.brief ? rules.extend_brief : edge ? rules.extend_edge : rules.extend;
                const auto [vx, vy] = detail::speed(scan, c, at_end);
                const bool guess = !touches_kept(ref);
                for (int f = ref.frame + (at_end ? 1 : -1); f >= 0 && f < frames; f += at_end ? 1 : -1) {
                    const auto dt = static_cast<float>(std::abs(scan.seconds(ref.frame, f)));
                    if (dt > reach) break;
                    const float on = std::min(dt, static_cast<float>(rules.extend_moving));
                    Box moved = ref.box;
                    moved.x += vx * on;
                    moved.y += vy * on;
                    moved = hull(ref.box, moved);
                    if (kind == Kind::Person || kind == Kind::Face) {
                        const float wider = rules.spread * dt * ref.box.h;
                        moved.x -= wider;
                        moved.w += 2 * wider;
                    }
                    put(f, moved, guess);
                }
            }
        }
        // The tracker lost it and found it again under another id.
        std::sort(chains.begin(), chains.end(),
                  [](const Chain& a, const Chain& b) { return a.at.front().frame < b.at.front().frame; });
        for (const Chain& a : chains) {
            if (a.brief) continue;
            for (const Chain& b : chains) {
                if (b.brief || b.at.front().frame <= a.at.back().frame) continue;
                const double gap = scan.seconds(a.at.back().frame, b.at.front().frame);
                if (gap > rules.bridge) break;
                const Box &from = a.at.back().box, &to = b.at.front().box;
                const float reach = std::max({from.h, to.h, from.w, to.w}) * (0.5f + 1.5f * static_cast<float>(gap));
                if (distance(from, to) > reach) continue;
                std::vector<At> at;
                fill(a.at.back(), b.at.front(), at);
                for (const auto& g : at) put(g.frame, g.box, g.guess);
            }
        }
    }
    return out;
}

// How much of a track's box is left visible, over the frames that have one: 0 to 1.
inline double share_shown(const Scan& scan, const Track& track, const std::vector<Cover>& plan) {
    constexpr int kSide = 16;
    double shown = 0;
    for (const int i : track.looks) {
        const Look& l = scan.looks[i];
        const Cover& c = plan[l.frame];
        if (c.all) continue;
        int open = 0;
        for (int n = 0; n < kSide * kSide; ++n) {
            const float x = l.box.x + l.box.w * (static_cast<float>(n % kSide) + 0.5f) / kSide;
            const float y = l.box.y + l.box.h * (static_cast<float>(n / kSide) + 0.5f) / kSide;
            open += std::none_of(c.boxes.begin(), c.boxes.end(), [&](const Box& b) {
                return x >= b.x && x < b.right() && y >= b.y && y < b.bottom();
            });
        }
        shown += static_cast<double>(open) / (kSide * kSide);
    }
    return track.looks.empty() ? 0 : shown / static_cast<double>(track.looks.size());
}

// The few frames that show every track as large as it gets, for a person to
// choose from. Each entry is a frame and the tracks to look for on it.
inline std::vector<std::pair<int, std::vector<int>>> preview_frames(const Scan& scan, const std::vector<Track>& tracks,
                                                                    size_t most) {
    std::map<int, std::vector<std::pair<int, float>>> on;   // frame -> track, how well it shows (1 is best)
    for (const auto& t : tracks) {
        const auto shows = [&](const Look& l) {
            const Box& b = l.box;
            const bool cut = b.x <= 2 || b.y <= 2 || b.right() >= scan.width - 2.f || b.bottom() >= scan.height - 2.f;
            return b.area() * l.score * (cut ? 0.5f : 1.f);
        };
        float best = 0;
        for (const int i : t.looks) best = std::max(best, shows(scan.looks[i]));
        for (const int i : t.looks)
            if (best > 0) on[scan.looks[i].frame].push_back({t.number, shows(scan.looks[i]) / best});
    }
    std::set<int> left;
    for (const auto& t : tracks) left.insert(t.number);
    std::map<int, std::vector<int>> picked;
    while (!left.empty() && picked.size() < most) {
        int frame = -1;
        float best = 0;
        for (const auto& [f, list] : on) {
            float sum = 0;
            for (const auto& [n, how] : list)
                if (left.count(n) && how > 0.6f) sum += how;
            if (sum > best) { best = sum; frame = f; }
        }
        if (frame < 0) break;
        for (const auto& [n, how] : on[frame])
            if (how > 0.6f && left.erase(n)) picked[frame].push_back(n);
    }
    return {picked.begin(), picked.end()};
}

}  // namespace zm::redact
