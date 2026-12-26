#include "zm/FrameRates.hpp"

#include <algorithm>

namespace zm {

namespace {
template <class Counts>
uint64_t most(const Counts& counts) {
    uint64_t n = 0;
    for (const auto& c : counts) n = std::max(n, c.second);
    return n;
}
}  // namespace

void FrameRates::captured(uint32_t stream) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++captured_[stream];
}

void FrameRates::analysed(const void* stage) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++analysed_[stage];
}

FrameRates::Rates FrameRates::take(double seconds, int64_t stream) {
    std::lock_guard<std::mutex> lock(mutex_);
    Rates r;
    if (seconds > 0) {
        const auto carried = stream < 0 ? captured_.end() : captured_.find(static_cast<uint32_t>(stream));
        r.capture = static_cast<double>(carried != captured_.end() ? carried->second : most(captured_)) / seconds;
        r.analysis = static_cast<double>(most(analysed_)) / seconds;
    }
    captured_.clear();
    analysed_.clear();
    return r;
}

}  // namespace zm
