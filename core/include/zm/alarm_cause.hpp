// What triggered an alarm, summarised the way ZoneMinder records it: a cause
// string such as "Motion, Object:person, dog", the labels seen, the zones they
// were in and the best score. The object cause and the score follow the rules
// in ZoneMinder's detector interface (labels once each in the order first
// seen; score = best confidence as 0-100).
//
// Used for one event (the alarm state's cause) and accumulated over a clip (the
// recorder's event cause). Header-only.
#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace zm {

inline bool is_marked(const nlohmann::json& object, const char* mark) {
    const auto it = object.is_object() ? object.find(mark) : object.end();
    return object.is_object() && it != object.end() && it->is_boolean() && it->get<bool>();
}
// A parked car, seen because something else moved nearby.
inline bool is_still(const nlohmann::json& object) { return is_marked(object, "still"); }
// Not seen often enough, or never seen to move, so it may not be there.
inline bool is_tentative(const nlohmann::json& object) { return is_marked(object, "tentative"); }
// Whether a detected object may raise an alarm.
inline bool counts(const nlohmann::json& object) { return !is_still(object) && !is_tentative(object); }

// A detection event in which nothing is known to have moved: no object counts. It
// isn't a trigger.
inline bool nothing_moved(const nlohmann::json& ev) {
    if (!ev.is_object()) return false;
    const auto type = ev.find("type");
    if (type == ev.end() || (*type != "detection" && *type != "tracked_detection" && *type != "segmentation")) return false;
    const auto objects = ev.find(*type == "segmentation" ? "objects" : "detections");
    return objects != ev.end() && objects->is_array() && !objects->empty() &&
           std::none_of(objects->begin(), objects->end(), counts);
}

class CauseSummary {
public:
    // Fold in one trigger event (a plugin event with a "type").
    void add(const nlohmann::json& ev) {
        if (!ev.is_object()) return;
        const std::string type = ev.value("type", std::string());
        if (type.empty()) return;
        ++triggers_;
        if (ev.contains("score") && ev["score"].is_number())
            max_score_ = std::max(max_score_, clamp_score(ev["score"].get<double>()));
        if (ev.contains("zones") && ev["zones"].is_array())
            for (const auto& z : ev["zones"])
                if (z.is_string()) add_unique(zones_, z.get<std::string>());

        if (type == "detection" || type == "tracked_detection") {
            bool any = false;
            if (ev.contains("detections") && ev["detections"].is_array()) {
                for (const auto& d : ev["detections"]) {
                    if (!d.is_object() || !counts(d)) continue;
                    const std::string label = d.value("label", std::string());
                    if (label.empty()) continue;
                    any = true;
                    add_unique(labels_, label);
                    if (d.contains("confidence") && d["confidence"].is_number())
                        max_score_ = std::max(max_score_, clamp_score(d["confidence"].get<double>() * 100));
                    if (d.contains("zones") && d["zones"].is_array())
                        for (const auto& z : d["zones"])
                            if (z.is_string()) add_unique(zones_, z.get<std::string>());
                }
            }
            add_unique(kinds_, any ? std::string(kObject) : std::string("Detection"));
        } else if (type == "motion" || type == "zone_motion") {
            add_unique(kinds_, "Motion");
        } else if (type == "audio_event") {
            add_unique(kinds_, "Audio");
        } else {
            add_unique(kinds_, type);
        }
    }

    // A forced alarm (the worker's trigger command) names its own cause.
    void add_forced(const std::string& cause, int score) {
        ++triggers_;
        add_unique(kinds_, cause.empty() ? std::string("Forced") : cause);
        max_score_ = std::max(max_score_, score);
    }

    // "Motion, Object:person, dog": each kind once, in the order first seen.
    std::string cause() const {
        std::string out;
        for (const std::string& k : kinds_) {
            if (!out.empty()) out += ", ";
            if (k == kObject) {
                out += "Object:";
                for (size_t i = 0; i < labels_.size(); ++i) { if (i) out += ", "; out += labels_[i]; }
            } else {
                out += k;
            }
        }
        return out;
    }

    const std::vector<std::string>& labels() const { return labels_; }
    const std::vector<std::string>& zones() const { return zones_; }
    int max_score() const { return max_score_; }   // 0 when nothing carried a score
    uint64_t triggers() const { return triggers_; }
    bool empty() const { return triggers_ == 0; }
    void clear() { *this = CauseSummary(); }

private:
    static constexpr const char* kObject = "\x01object";   // placeholder, never a real kind
    static int clamp_score(double v) { return static_cast<int>(std::lround(std::clamp(v, 0.0, 255.0))); }
    static void add_unique(std::vector<std::string>& v, const std::string& s) {
        if (std::find(v.begin(), v.end(), s) == v.end()) v.push_back(s);
    }

    std::vector<std::string> kinds_, labels_, zones_;
    int max_score_ = 0;
    uint64_t triggers_ = 0;
};

}  // namespace zm
