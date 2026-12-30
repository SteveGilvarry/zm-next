#pragma once
// pts_timeline.hpp - one steadily increasing time for a camera stream.
//
// A camera's timestamps start again on every connection, and may jump when it
// sets its clock. Everything downstream (segment lengths, post-roll, tracking,
// playback) measures time by them, so this maps them onto one timeline: the time
// since `epoch`, carried on by the time that really passed. Streams with the same
// epoch can be compared, however far apart they connected.
//
// Pure header: no FFmpeg, no clock; the caller passes a monotonic time in
// microseconds. tests/test_pts_timeline.cpp drives it.

#include <algorithm>
#include <cstdint>

namespace zm::capture {

class PtsTimeline {
public:
    enum Track { Video = 0, Audio = 1 };
    // Larger steps than these are a changed clock. Forward steps are measured
    // against the time that passed, so a stalled camera keeps its gap.
    static constexpr int64_t kMaxStepBack = 2000000;
    static constexpr int64_t kMaxStepAhead = 10000000;
    static constexpr int64_t kMaxGuess = 100000;

    explicit PtsTimeline(int64_t epoch = 0) : last_now_(epoch) {}

    // A new connection, playing since `opened`: the next timestamp, of either track,
    // starts a new base that both share, which keeps sound and picture in step.
    // Frames may be handed over well after `opened`, several seconds at once.
    void on_connect(int64_t opened) {
        rebase_ = true;
        base_ = expected(opened);
        for (auto& t : tracks_) t = {};
    }

    int64_t map(Track track, int64_t raw, int64_t now) {
        State& t = tracks_[track];
        if (rebase_) {
            offset_ = base_ - raw;
            rebase_ = false;
        }
        if (t.seen) {
            const int64_t step = raw - t.raw;
            if (step < -kMaxStepBack || step > now - t.now + kMaxStepAhead)
                t.shift = t.out + (now - t.now) - raw - offset_;
        }
        t.seen = true;
        t.raw = raw;
        t.now = now;
        return emit(t, raw + offset_ + t.shift, now);
    }

    // For a packet that carries no timestamp.
    int64_t map_missing(Track track, int64_t now) {
        State& t = tracks_[track];
        // The camera's next timestamp may follow on from the last one however long
        // it took to arrive, so an estimate goes only a little past that.
        const int64_t out = t.seen    ? t.out + std::min(now - t.out_now, kMaxGuess)
                            : rebase_ ? base_
                                      : expected(now);
        return emit(t, out, now);
    }

private:
    struct State {
        bool seen = false;       // raw/now hold this track's last timestamp
        int64_t raw = 0, now = 0;
        int64_t out = 0, out_now = 0;
        int64_t shift = 0;       // this track's own correction after a clock change
    };

    int64_t expected(int64_t now) const { return last_out_ + (now - last_now_); }

    int64_t emit(State& t, int64_t out, int64_t now) {
        t.out = out;
        t.out_now = now;
        last_out_ = std::max(last_out_, out);
        last_now_ = now;
        return out;
    }

    State tracks_[2];
    bool rebase_ = false;
    int64_t base_ = 0;           // where the new connection starts, until rebase_ is done
    int64_t offset_ = 0;
    int64_t last_out_ = 0, last_now_;
};

}  // namespace zm::capture
