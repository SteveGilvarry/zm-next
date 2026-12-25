#pragma once
// detect_run.hpp - running a HwBackend for one frame, and noticing when the GPU
// behind it is gone. No GPU or model needed; tests/test_detect_run.cpp.

#include "hw_backend.hpp"

#include <stdexcept>
#include <vector>

namespace zm::hw {

// A decoded surface, given back when this goes out of scope. Decoders have a fixed
// pool, so one lost to an exception is lost for good.
class HeldSurface {
public:
    HeldSurface(HwBackend& be, uint64_t av_frame) : be_(be), s_(be.acquire(av_frame)) {}
    ~HeldSurface() { release(); }
    HeldSurface(const HeldSurface&) = delete;
    HeldSurface& operator=(const HeldSurface&) = delete;
    void release() { if (s_.owner) be_.release(s_); }
    const Surface& get() const { return s_; }
    explicit operator bool() const { return s_.owner != nullptr; }

private:
    HwBackend& be_;
    Surface s_;
};

// Objects in `crop` of the surface ({} = all of it), in pixels of the whole
// picture. Throws when the backend can't.
inline std::vector<Detection> detect(HwBackend& be, const Surface& s, Region crop, float conf,
                                     const std::vector<int>& allow) {
    const DeviceTensor t = be.preprocess(s, crop);
    if (!t.valid()) throw std::runtime_error("preprocessing the picture failed");
    auto boxes = be.infer(t, conf, allow);
    for (auto& b : boxes) {
        b.x += static_cast<float>(t.org_x);
        b.y += static_cast<float>(t.org_y);
    }
    return boxes;
}

// What to do about failed detections. A GPU that is lost stays lost for this
// process, so after kInARow failures ask for a restart, but only if detection
// worked before: otherwise (no model, no memory) a restart would change nothing
// and cut the recording each time.
class FaultPolicy {
public:
    static constexpr int kInARow = 5;
    enum class Action { None, Report, Restart };

    Action failed() {
        if (reported_ || ++row_ < kInARow) return Action::None;
        if (worked_) return Action::Restart;
        reported_ = true;
        return Action::Report;
    }
    // True when this ends a fault that was reported.
    bool worked() {
        const bool recovered = reported_;
        worked_ = true;
        reported_ = false;
        row_ = 0;
        return recovered;
    }

private:
    int row_ = 0;
    bool worked_ = false, reported_ = false;
};

}  // namespace zm::hw
