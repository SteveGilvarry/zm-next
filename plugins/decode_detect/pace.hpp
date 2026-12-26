// Which decoded pictures to look at when there is a limit per second.
//
// Every picture still has to be decoded, because the next one builds on it; the
// limit saves the motion gate and the inference. Header-only so it can be unit
// tested on any machine.
#pragma once

namespace zm::gate {

class Pace {
public:
    explicit Pace(double fps = 0) : period_(fps > 0 ? 1 / fps : 0) {}   // 0: every picture
    double period() const { return period_; }

    // Look at the picture taken at `t` seconds?
    bool due(double t) {
        if (period_ <= 0) return true;
        // Start afresh after a gap, or when the camera's clock restarts.
        if (t - next_ > period_ || next_ - t > period_) next_ = t;
        if (t < next_ - kJitter) return false;
        next_ += period_;
        return true;
    }

private:
    static constexpr double kJitter = 0.002;   // camera timestamps are not exact
    double period_;
    double next_ = -1e18;
};

}  // namespace zm::gate
