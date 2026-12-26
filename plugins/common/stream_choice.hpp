#pragma once
// stream_choice.hpp - which of a camera's streams a node uses when its
// stream_filter doesn't say: the smallest to decode, the largest to record.
//
// The capture's StreamMetadata gives each stream's size and how many streams the
// camera sends. The choice waits until they have all reported, or kWaitUs for one
// that doesn't, and moves if a better one comes later. Metadata without that count
// is not from a capture (encode_ffmpeg announces its own output) and is no
// candidate; a node that hears of no candidates uses the first stream it sees.
//
// Not thread safe. The caller passes a monotonic time in microseconds.

#include <algorithm>
#include <cstdint>
#include <map>

namespace zm {

class StreamChoice {
public:
    enum class Prefer { Smallest, Largest };
    static constexpr int64_t kWaitUs = 5000000;

    explicit StreamChoice(Prefer prefer) : prefer_(prefer) {}

    // The pipeline names the stream.
    void set(uint32_t id) {
        fixed_ = true;
        chosen_ = id;
    }

    // Video StreamMetadata. `streams` is the capture's count, 0 when absent.
    void announced(uint32_t id, int width, int height, int streams, int64_t now) {
        if (fixed_ || width <= 0 || height <= 0 || streams <= 0) return;
        if (sizes_.empty()) first_ = now;
        expected_ = std::max(expected_, static_cast<size_t>(streams));
        sizes_[id] = static_cast<int64_t>(width) * height;
        if (chosen_ >= 0 || sizes_.size() >= expected_) chosen_ = best();
    }

    // The stream to use, asked with each frame's stream id. -1 = not known yet.
    int64_t for_frame(uint32_t id, int64_t now) {
        if (chosen_ < 0) {
            if (sizes_.empty()) chosen_ = id;
            else if (now - first_ >= kWaitUs) chosen_ = best();
        }
        return chosen_;
    }

private:
    // The lowest id among equals, so a reconnect never moves the choice.
    int64_t best() const {
        auto pick = sizes_.begin();
        for (auto it = sizes_.begin(); it != sizes_.end(); ++it)
            if (prefer_ == Prefer::Smallest ? it->second < pick->second : it->second > pick->second) pick = it;
        return pick->first;
    }

    Prefer prefer_;
    bool fixed_ = false;
    int64_t chosen_ = -1;
    size_t expected_ = 0;
    int64_t first_ = 0;                  // when the first candidate was announced
    std::map<uint32_t, int64_t> sizes_;  // pixels, by stream id
};

}  // namespace zm
