// A simulated camera beside a straight road, for testing speed measurement at any angle.
//
// It deliberately does not share the plugin's maths: the lens is equidistant (the plugin
// assumes a division model) and the vehicle is a 3D body on wheels (the plugin assumes a
// flat footprint), so the tests also cover how well those simplifications hold.
#pragma once

#include "speed_core.hpp"

#include <algorithm>
#include <cmath>
#include <random>
#include <string>
#include <vector>

namespace sim {

using zm::speed::Pt;
constexpr double kPi = 3.14159265358979323846;

// Road axes: x along the road, y across it (camera at the origin), z up.
struct Camera {
    double w = 3840, h = 2160;
    double height = 3.0;      // metres above the road
    double angle_deg = 0;     // 0 looks straight across the road, 90 looks along it
    double tilt_deg = 5;      // downwards
    double hfov_deg = 100;
    bool wide_lens = true;    // equidistant (bends straight lines); false = no distortion

    bool project(double x, double y, double z, Pt& out) const {
        const double a = angle_deg * kPi / 180, t = tilt_deg * kPi / 180, dz = z - height;
        const double right = x * std::cos(a) - y * std::sin(a), ahead = x * std::sin(a) + y * std::cos(a);
        const double fwd = ahead * std::cos(t) - dz * std::sin(t), down = -dz * std::cos(t) - ahead * std::sin(t);
        if (fwd < 0.3) return false;
        const double half = hfov_deg * kPi / 360, r = std::hypot(right, down);
        const double th = std::atan2(r, fwd);
        const double rad = wide_lens ? th / half * w / 2 : std::tan(th) / std::tan(half) * w / 2;
        out.x = w / 2 + (r > 1e-9 ? right / r * rad : 0);
        out.y = h / 2 + (r > 1e-9 ? down / r * rad : 0);
        return true;
    }
    bool sees(Pt p) const { return p.x >= 0 && p.x < w && p.y >= 0 && p.y < h; }
};

struct Vehicle { double length = 4.5, width = 1.8, height = 1.5; };

// The box a perfect detector would draw, clipped to the frame like a real one.
inline bool box_of(const Camera& c, const Vehicle& v, double x, double y, zm::speed::Box& b) {
    double l = 1e9, r = -1e9, top = 1e9, bot = -1e9;
    auto add = [&](double dx, double dy, double z) {
        Pt p;
        if (!c.project(x + dx * v.length, y + dy * v.width, z, p)) return false;
        l = std::min(l, p.x); r = std::max(r, p.x); top = std::min(top, p.y); bot = std::max(bot, p.y);
        return true;
    };
    for (double sy : {-1.0, 1.0})
        for (double sx : {-1.0, 1.0}) {
            if (!add(sx * .30, sy * .47, 0)) return false;                       // tyres on the road
            for (double z : {.25, .8})                                            // body, rounded corners
                if (!add(sx * .5, sy * .36, z) || !add(sx * .43, sy * .5, z)) return false;
            if (!add(sx * .25, sy * .42, v.height)) return false;                 // roof
        }
    l = std::max(l, 0.0); top = std::max(top, 0.0); r = std::min(r, c.w - 1); bot = std::min(bot, c.h - 1);
    if (r - l < 20 || bot - top < 20) return false;
    b = {l, top, r - l, bot - top};
    return true;
}

// Four or more measured points plus the two road edges, as an owner would supply them.
inline zm::speed::CalibrationInput calibration(const Camera& c, double x0, double x1, double near_y, double far_y,
                                               double px_noise = 1.0, unsigned seed = 1) {
    std::mt19937 rng(seed);
    std::normal_distribution<double> n(0, px_noise);
    zm::speed::CalibrationInput in;
    in.frame_w = c.w; in.frame_h = c.h;
    for (double y : {near_y, far_y}) {
        std::vector<Pt> edge;
        std::vector<double> xs;
        for (int i = 0; i <= 200; ++i) {          // whatever part of the edge is in the picture
            const double x = x0 + (x1 - x0) * i / 200;
            Pt p;
            if (c.project(x, y, 0, p) && c.sees(p)) xs.push_back(x);
        }
        if (xs.size() < 9) continue;
        for (int i = 0; i <= 8; ++i) {
            const double x = xs[(xs.size() - 1) * i / 8];
            Pt p;
            c.project(x, y, 0, p);
            p.x += n(rng); p.y += n(rng);
            edge.push_back(p);
            if (i % 4 == 0) in.points.push_back({p, {x, y}});
        }
        in.straight_lines.push_back(edge);
    }
    return in;
}

struct Pass {
    double kmh = 50, lane_y = 8, x_from = -40, x_to = 40, fps = 25, box_noise_px = 3;
    Vehicle vehicle;
    unsigned seed = 7;
};

struct Seen { uint64_t pts; zm::speed::Box box; };

inline std::vector<Seen> drive(const Camera& c, const Pass& p) {
    std::mt19937 rng(p.seed);
    std::normal_distribution<double> n(0, p.box_noise_px);
    std::vector<Seen> out;
    const double v = p.kmh / 3.6 * (p.x_to > p.x_from ? 1 : -1);
    const double T = std::abs(p.x_to - p.x_from) / std::abs(v);
    for (int i = 0; i / p.fps < T; ++i) {
        zm::speed::Box b;
        if (!box_of(c, p.vehicle, p.x_from + v * i / p.fps, p.lane_y, b)) continue;
        const double l = b.x + n(rng), r = b.x + b.w + n(rng), t = b.y + n(rng), d = b.y + b.h + n(rng);
        out.push_back({1000000ull + static_cast<uint64_t>(i * 1e6 / p.fps), {l, t, r - l, d - t}});
    }
    return out;
}

}  // namespace sim
