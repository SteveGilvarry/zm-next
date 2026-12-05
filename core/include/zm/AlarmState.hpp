// The monitor's alarm state, as ZoneMinder reports it: Idle, Alarm while
// something is triggering, Alert for a while after the last trigger, then Idle.
// The `trigger` worker command can force the state on or off, like zmtrigger and
// zmu do for zmc.
//
// Pure logic with the clock passed in, so it is unit tested without threads.
// Not thread safe: the owner serialises calls.
#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace zm {

// Ids and names match ZoneMinder's Monitor::State and State_Strings, which is
// what the canonical state_changed socket event carries.
enum class AlarmLevel : uint32_t { Unknown = 0, Idle = 1, PreAlarm = 2, Alarm = 3, Alert = 4 };

inline const char* alarm_level_name(AlarmLevel s) {
    switch (s) {
        case AlarmLevel::Idle:     return "IDLE";
        case AlarmLevel::PreAlarm: return "PREALARM";
        case AlarmLevel::Alarm:    return "ALARM";
        case AlarmLevel::Alert:    return "ALERT";
        default:                   return "Unknown";
    }
}

class AlarmState {
public:
    struct Config {
        int64_t hold_ms = 2000;    // Alarm lasts this long after the last trigger
        int64_t alert_ms = 10000;  // then Alert lasts this long before Idle
    };

    enum class Force { None, On, Off };

    struct Transition {
        AlarmLevel from = AlarmLevel::Idle;
        AlarmLevel to = AlarmLevel::Idle;
        std::string cause;   // what triggered it; empty when it just timed out
        int score = 0;
        bool forced = false; // caused by the trigger command
    };

    AlarmState() = default;
    explicit AlarmState(Config cfg) : cfg_(cfg) {}

    void set_config(Config cfg) { cfg_ = cfg; }

    AlarmLevel level() const { return level_; }
    Force force() const { return force_; }
    const std::string& cause() const { return cause_; }
    int score() const { return score_; }

    // A plugin reported something that counts as a trigger. Ignored while the
    // state is forced either way.
    std::optional<Transition> activity(int64_t now_ms, const std::string& cause, int score) {
        if (force_ != Force::None) return std::nullopt;
        last_activity_ms_ = now_ms;
        if (level_ == AlarmLevel::Alarm) {
            if (score > score_) score_ = score;
            return std::nullopt;
        }
        return move_to(AlarmLevel::Alarm, cause, score, false);
    }

    // trigger on: Alarm until off or cancel, whatever the plugins report.
    std::optional<Transition> force_on(int64_t now_ms, const std::string& cause, int score) {
        force_ = Force::On;
        last_activity_ms_ = now_ms;
        if (level_ == AlarmLevel::Alarm) { cause_ = cause; score_ = score; return std::nullopt; }
        return move_to(AlarmLevel::Alarm, cause, score, true);
    }

    // trigger off: Idle until on or cancel, whatever the plugins report.
    std::optional<Transition> force_off(const std::string& cause) {
        force_ = Force::Off;
        if (level_ == AlarmLevel::Idle) return std::nullopt;
        return move_to(AlarmLevel::Idle, cause, 0, true);
    }

    // trigger cancel: back to following the plugins. A forced alarm winds down
    // through Alert like any other.
    std::optional<Transition> cancel(int64_t now_ms) {
        const Force was = force_;
        force_ = Force::None;
        if (was != Force::On) return std::nullopt;
        alert_since_ms_ = now_ms;
        return move_to(AlarmLevel::Alert, "", 0, true);
    }

    // Call regularly; returns a transition when a timer runs out.
    std::optional<Transition> tick(int64_t now_ms) {
        if (force_ != Force::None) return std::nullopt;
        if (level_ == AlarmLevel::Alarm && now_ms - last_activity_ms_ >= cfg_.hold_ms) {
            alert_since_ms_ = now_ms;
            return move_to(AlarmLevel::Alert, "", 0, false);
        }
        if (level_ == AlarmLevel::Alert && now_ms - alert_since_ms_ >= cfg_.alert_ms)
            return move_to(AlarmLevel::Idle, "", 0, false);
        return std::nullopt;
    }

private:
    std::optional<Transition> move_to(AlarmLevel to, const std::string& cause, int score, bool forced) {
        Transition t;
        t.from = level_; t.to = to; t.cause = cause; t.score = score; t.forced = forced;
        level_ = to;
        cause_ = cause;
        score_ = score;
        return t;
    }

    Config cfg_;
    AlarmLevel level_ = AlarmLevel::Idle;
    Force force_ = Force::None;
    std::string cause_;
    int score_ = 0;
    int64_t last_activity_ms_ = 0;
    int64_t alert_since_ms_ = 0;
};

}  // namespace zm
