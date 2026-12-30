// Matches a sound with an object in a zone by time, for the sound rule.
//
// Works on pts_usec, which sound and video of one camera share, and not on arrival:
// a sound is classified a window after it was heard, a picture as soon as it is seen.
#pragma once

#include <algorithm>
#include <cstdint>

namespace zm::analytics {

// A stretch of time in which something kept coming back within the rule's time.
struct Span {
    bool valid = false;
    uint64_t first = 0, last = 0;
};

// Adds a sample. Returns true if it starts a new stretch.
inline bool span_add(Span& s, uint64_t pts, uint64_t within) {
    if (!s.valid || pts > s.last + within || pts + within < s.first) {
        s = {true, pts, pts};
        return true;
    }
    s.first = std::min(s.first, pts);
    s.last = std::max(s.last, pts);
    return false;
}

struct SoundState {
    Span sound, object;
    bool fired = false;   // for the current pair of stretches
};

// Adds a sample to `which`, one of the state's two spans. Returns true when the two are
// first within `within` of each other, and again only once either starts a new stretch.
inline bool sound_step(SoundState& s, Span& which, uint64_t pts, uint64_t within) {
    if (span_add(which, pts, within)) s.fired = false;
    if (s.fired || !s.sound.valid || !s.object.valid) return false;
    const uint64_t later = std::max(s.sound.first, s.object.first);
    const uint64_t earlier = std::min(s.sound.last, s.object.last);
    s.fired = later <= earlier + within;
    return s.fired;
}

}  // namespace zm::analytics
