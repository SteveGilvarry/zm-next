#pragma once

#include <cstdint>
#include <map>
#include <mutex>

namespace zm {

// Counts the pictures a worker captures and the ones it looks at, for the frame
// rates in the socket's STATS message. Thread-safe.
class FrameRates {
public:
    struct Rates {
        double capture = 0;
        double analysis = 0;
    };

    void captured(uint32_t stream);
    // `stage`: whichever plugin looked. A picture that passes through two of them
    // counts for each, and the busiest one is the rate.
    void analysed(const void* stage);

    // Rates over the `seconds` since the last call, then start again. Capture is
    // `stream`'s; if the camera sends no such stream (the socket carries an
    // encoder's output), its fastest.
    Rates take(double seconds, int64_t stream);

private:
    std::mutex mutex_;
    std::map<uint32_t, uint64_t> captured_;
    std::map<const void*, uint64_t> analysed_;
};

}  // namespace zm
