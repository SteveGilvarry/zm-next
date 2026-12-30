// ZoneMinder zones applied to motion regions and detections. decode_detect, detect_onnx
// and detect_seg share this file.
//
// Mapping from ZoneMinder zone types (docs/Plugin_Config_Reference.md has the
// user-facing version):
//   Active, Inclusive, Exclusive  motion and detections count only where they
//                                 overlap one of these. With none configured the
//                                 whole frame counts.
//   Inactive                      motion and detections centred inside are dropped,
//                                 whatever else they overlap.
//   Preclusive                    motion touching one suppresses the whole frame.
//   Privacy                       ignored here (privacy_mask handles it).
//
// Header-only and free of backend types so it can be unit tested on any machine.
#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace zm::zones {

struct Pt { float x = 0, y = 0; };
struct Rect { float x = 0, y = 0, w = 0, h = 0; };

enum class Kind { Active, Inactive, Preclusive };

struct Zone {
    std::string name;
    Kind kind = Kind::Active;
    bool percent = false;        // points are 0-100 of the frame, not pixels
    std::vector<Pt> points;      // as configured
    std::vector<Pt> px;          // in frame pixels, filled by ZoneSet::resolve()
    int min_pixel_threshold = 0; // ZoneMinder MinPixelThreshold, 0 = unset
};

inline bool point_in_polygon(const std::vector<Pt>& poly, float x, float y) {
    bool in = false;
    for (size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++) {
        const Pt& a = poly[i];
        const Pt& b = poly[j];
        if ((a.y > y) != (b.y > y) && x < (b.x - a.x) * (y - a.y) / (b.y - a.y) + a.x) in = !in;
    }
    return in;
}

namespace detail {
inline float cross(const Pt& o, const Pt& a, const Pt& b) {
    return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
}
inline bool segments_cross(const Pt& p1, const Pt& p2, const Pt& q1, const Pt& q2) {
    const float d1 = cross(q1, q2, p1), d2 = cross(q1, q2, p2);
    const float d3 = cross(p1, p2, q1), d4 = cross(p1, p2, q2);
    return ((d1 > 0) != (d2 > 0)) && ((d3 > 0) != (d4 > 0));
}
}  // namespace detail

// True when the rectangle and the polygon share any area.
inline bool rect_overlaps_polygon(const Rect& r, const std::vector<Pt>& poly) {
    if (poly.size() < 3 || r.w <= 0 || r.h <= 0) return false;
    const float x2 = r.x + r.w, y2 = r.y + r.h;
    for (const Pt& p : poly)
        if (p.x >= r.x && p.x <= x2 && p.y >= r.y && p.y <= y2) return true;   // vertex in rect
    const Pt c[4] = {{r.x, r.y}, {x2, r.y}, {x2, y2}, {r.x, y2}};
    for (const Pt& p : c)
        if (point_in_polygon(poly, p.x, p.y)) return true;                     // corner in polygon
    for (size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++)
        for (int k = 0; k < 4; ++k)
            if (detail::segments_cross(poly[i], poly[j], c[k], c[(k + 1) % 4])) return true;
    return false;
}

class ZoneSet {
public:
    // Parse the `zones` config array. Entries: {name, type, points: [[x,y],...],
    // units: "pixels" | "percent", min_pixel_threshold}. Zones with fewer than
    // three points, and Privacy zones, are skipped. Returns how many were kept.
    size_t load(const nlohmann::json& arr, std::vector<std::string>* skipped = nullptr) {
        zones_.clear();
        w_ = h_ = 0;
        if (!arr.is_array()) return 0;
        for (const auto& z : arr) {
            if (!z.is_object()) continue;
            Zone out;
            out.name = z.value("name", std::string());
            std::string type = z.value("type", std::string("Active"));
            std::transform(type.begin(), type.end(), type.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            if (type == "privacy") continue;
            if (type == "inactive") out.kind = Kind::Inactive;
            else if (type == "preclusive") out.kind = Kind::Preclusive;
            else if (type == "active" || type == "inclusive" || type == "exclusive") out.kind = Kind::Active;
            else { if (skipped) skipped->push_back(out.name + " (unknown type " + type + ")"); continue; }
            out.percent = z.value("units", std::string("pixels")) == "percent";
            if (z.contains("points") && z["points"].is_array())
                for (const auto& p : z["points"])
                    if (p.is_array() && p.size() == 2 && p[0].is_number() && p[1].is_number())
                        out.points.push_back({p[0].get<float>(), p[1].get<float>()});
            if (out.points.size() < 3) { if (skipped) skipped->push_back(out.name + " (fewer than 3 points)"); continue; }
            if (z.contains("min_pixel_threshold") && z["min_pixel_threshold"].is_number_integer())
                out.min_pixel_threshold = z["min_pixel_threshold"].get<int>();
            zones_.push_back(std::move(out));
        }
        has_active_ = std::any_of(zones_.begin(), zones_.end(), [](const Zone& z) { return z.kind == Kind::Active; });
        return zones_.size();
    }

    bool empty() const { return zones_.empty(); }
    size_t size() const { return zones_.size(); }

    // Lowest MinPixelThreshold among the zones that count motion, 0 if none set one.
    int min_pixel_threshold() const {
        int best = 0;
        for (const Zone& z : zones_)
            if (z.kind == Kind::Active && z.min_pixel_threshold > 0 &&
                (best == 0 || z.min_pixel_threshold < best)) best = z.min_pixel_threshold;
        return best;
    }

    // Convert the configured points to frame pixels. Cheap to call every frame:
    // it only works when the frame size changes.
    void resolve(int width, int height) {
        if (width == w_ && height == h_) return;
        w_ = width; h_ = height;
        for (Zone& z : zones_) {
            z.px = z.points;
            if (z.percent)
                for (Pt& p : z.px) { p.x = p.x * width / 100.0f; p.y = p.y * height / 100.0f; }
        }
    }

    // Does this rectangle count? It must overlap a counting zone (when there is
    // one) and its centre must not sit in an Inactive zone.
    bool counts(const Rect& r) const {
        const float cx = r.x + r.w / 2, cy = r.y + r.h / 2;
        bool active = !has_active_;
        for (const Zone& z : zones_) {
            if (z.kind == Kind::Inactive && point_in_polygon(z.px, cx, cy)) return false;
            if (z.kind == Kind::Active && !active && rect_overlaps_polygon(r, z.px)) active = true;
        }
        return active;
    }

    bool touches_preclusive(const Rect& r) const {
        for (const Zone& z : zones_)
            if (z.kind == Kind::Preclusive && rect_overlaps_polygon(r, z.px)) return true;
        return false;
    }

    // Names of the counting zones a rectangle overlaps, for the detection event.
    std::vector<std::string> names(const Rect& r) const {
        std::vector<std::string> out;
        for (const Zone& z : zones_)
            if (z.kind == Kind::Active && !z.name.empty() && rect_overlaps_polygon(r, z.px)) out.push_back(z.name);
        return out;
    }

    // Motion regions for one frame: none if any touches a Preclusive zone,
    // otherwise the ones that count. T needs x, y, w, h members.
    template <class T>
    std::vector<T> filter_motion(const std::vector<T>& regions) const {
        std::vector<T> out;
        for (const T& r : regions) {
            const Rect q{static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.w), static_cast<float>(r.h)};
            if (touches_preclusive(q)) return {};
            if (counts(q)) out.push_back(r);
        }
        return out;
    }

private:
    std::vector<Zone> zones_;
    bool has_active_ = false;
    int w_ = 0, h_ = 0;
};

}  // namespace zm::zones
