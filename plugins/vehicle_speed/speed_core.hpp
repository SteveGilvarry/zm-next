// Vehicle speed from tracked boxes: camera calibration and the per-pass fit.
//
// No plugin ABI here on purpose, so it can be unit-tested standalone (see
// tests/test_speed_core.cpp, which drives it with a simulated camera).
//
// The calibration maps image pixels to metres on a flat road: one lens-bend
// coefficient plus a homography, from points whose road position was measured.
// A pass is then fitted as a whole: a vehicle-shaped footprint moving at constant
// velocity over that road, whose projected left, right and bottom best explain the
// boxes. Nothing assumes a camera angle; an angle that shows little just widens
// the margin that comes out of the fit.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace zm::speed {

struct Pt { double x = 0, y = 0; };
struct Box { double x = 0, y = 0, w = 0, h = 0; };
struct PointPair { Pt image, road; };   // pixels, metres

namespace detail {

// Solve A x = b in place (n x n, row major) with partial pivoting. False if singular.
inline bool solve_linear(std::vector<double>& A, std::vector<double>& b, int n) {
    double big = 0;
    for (double v : A) big = std::max(big, std::abs(v));
    for (int c = 0; c < n; ++c) {
        int p = c;
        for (int r = c + 1; r < n; ++r)
            if (std::abs(A[r * n + c]) > std::abs(A[p * n + c])) p = r;
        if (!(std::abs(A[p * n + c]) > big * 1e-13)) return false;
        if (p != c) {
            for (int k = 0; k < n; ++k) std::swap(A[p * n + k], A[c * n + k]);
            std::swap(b[p], b[c]);
        }
        for (int r = c + 1; r < n; ++r) {
            const double f = A[r * n + c] / A[c * n + c];
            for (int k = c; k < n; ++k) A[r * n + k] -= f * A[c * n + k];
            b[r] -= f * b[c];
        }
    }
    for (int r = n - 1; r >= 0; --r) {
        for (int k = r + 1; k < n; ++k) b[r] -= A[r * n + k] * b[k];
        b[r] /= A[r * n + r];
    }
    return true;
}

struct FitResult {
    std::vector<double> x;     // best parameters
    std::vector<double> cov;   // their covariance, for residuals of unit variance
    bool ok = false;
};

// Levenberg-Marquardt with a Huber loss and a numeric Jacobian. `residuals(x, out)`
// fills `out` with residuals scaled to unit standard deviation.
template <class F>
FitResult least_squares(F&& residuals, std::vector<double> x, const std::vector<double>& step) {
    const int n = static_cast<int>(x.size());
    std::vector<double> r, r2, J, H, g, A, d;
    auto cost = [](const std::vector<double>& e) {
        double c = 0;
        for (double v : e) { const double a = std::abs(v); c += a < 1.5 ? 0.5 * v * v : 1.5 * a - 1.125; }
        return c;
    };
    auto normal = [&] {
        const int m = static_cast<int>(r.size());
        J.assign(static_cast<std::size_t>(m) * n, 0);
        for (int k = 0; k < n; ++k) {
            const double keep = x[k];
            x[k] = keep + step[k]; residuals(x, r2);
            auto lo = r2;
            x[k] = keep - step[k]; residuals(x, lo);
            x[k] = keep;
            for (int i = 0; i < m; ++i) J[i * n + k] = (r2[i] - lo[i]) / (2 * step[k]);
        }
        H.assign(static_cast<std::size_t>(n) * n, 0); g.assign(n, 0);
        for (int i = 0; i < m; ++i) {
            const double a = std::abs(r[i]), w = a < 1.5 ? 1 : 1.5 / a;
            for (int p = 0; p < n; ++p) {
                g[p] -= w * J[i * n + p] * r[i];
                for (int q = 0; q < n; ++q) H[p * n + q] += w * J[i * n + p] * J[i * n + q];
            }
        }
    };
    FitResult out;
    residuals(x, r);
    double c = cost(r), lambda = 1e-3;
    for (int it = 0; it < 60; ++it) {
        normal();
        bool better = false;
        double gain = 0;
        for (int tries = 0; tries < 8 && !better; ++tries) {
            A = H; d = g;
            for (int p = 0; p < n; ++p) A[p * n + p] += lambda * (H[p * n + p] + 1e-12);
            if (solve_linear(A, d, n)) {
                auto y = x;
                for (int p = 0; p < n; ++p) y[p] += d[p];
                residuals(y, r2);
                const double c2 = cost(r2);
                if (c2 < c) { gain = c - c2; x = y; r = r2; c = c2; better = true; lambda = std::max(lambda / 5, 1e-9); break; }
            }
            lambda *= 6;
        }
        if (!better || gain < 1e-7 * (c + 1e-9)) break;
    }
    normal();
    out.x = x; out.cov.assign(static_cast<std::size_t>(n) * n, 0);
    for (int k = 0; k < n; ++k) {
        A = H; std::vector<double> e(n, 0); e[k] = 1;
        if (!solve_linear(A, e, n)) return out;
        for (int p = 0; p < n; ++p) out.cov[p * n + k] = e[p];
    }
    out.ok = std::isfinite(c);
    return out;
}

inline double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
}

inline double cross(Pt o, Pt a, Pt b) { return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x); }

inline std::vector<Pt> hull(std::vector<Pt> p) {
    std::sort(p.begin(), p.end(), [](Pt a, Pt b) { return a.x < b.x || (a.x == b.x && a.y < b.y); });
    std::vector<Pt> h;
    for (int pass = 0; pass < 2; ++pass) {
        const std::size_t base = h.size();
        for (const Pt& q : p) {
            while (h.size() >= base + 2 && cross(h[h.size() - 2], h.back(), q) <= 0) h.pop_back();
            h.push_back(q);
        }
        h.pop_back();
        std::reverse(p.begin(), p.end());
    }
    return h;
}

inline bool inside(const std::vector<Pt>& poly, Pt p) {
    bool in = false;
    for (std::size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++)
        if ((poly[i].y > p.y) != (poly[j].y > p.y) &&
            p.x < (poly[j].x - poly[i].x) * (p.y - poly[i].y) / (poly[j].y - poly[i].y) + poly[i].x)
            in = !in;
    return in;
}

}  // namespace detail

struct CalibrationInput {
    double frame_w = 0, frame_h = 0;               // the picture the points were marked on
    std::vector<PointPair> points;                 // at least four, not all on one line
    std::vector<std::vector<Pt>> straight_lines;   // image points along things that are straight in reality
};

class Calibration {
public:
    // Fits the lens and the road plane, or says in `error` why the input cannot work.
    static std::optional<Calibration> solve(const CalibrationInput& in, std::string& error) {
        if (in.frame_w <= 0 || in.frame_h <= 0) { error = "frame size is missing"; return std::nullopt; }
        if (in.points.size() < 4) { error = "at least 4 measured points are needed"; return std::nullopt; }
        Calibration c;
        c.cx_ = in.frame_w / 2; c.cy_ = in.frame_h / 2; c.r_ = in.frame_w / 2;

        // The lens bend can only be seen in lines, or in points beyond the four
        // that the road plane needs. Without either, assume an undistorted lens.
        bool bend = in.points.size() > 5;
        for (const auto& l : in.straight_lines) bend |= l.size() >= 3;
        double best = std::numeric_limits<double>::infinity();
        auto score = [&](double k) { c.k_ = k; return c.misfit(in); };
        double k0 = 0;
        if (bend) {
            for (double k = -0.6; k <= 0.2; k += 0.02) if (const double s = score(k); s < best) { best = s; k0 = k; }
            double a = k0 - 0.02, b = k0 + 0.02;
            for (int i = 0; i < 40; ++i) {
                const double m1 = a + (b - a) / 3, m2 = b - (b - a) / 3;
                if (score(m1) < score(m2)) b = m2; else a = m1;
            }
            k0 = (a + b) / 2;
        }
        c.k_ = k0;
        if (!c.fit_plane(in.points)) {
            error = "the measured points do not span the road; include points on both sides of it";
            return std::nullopt;
        }
        // How far each measured point lands from where it was marked.
        double sum = 0, worst = 0;
        std::size_t which = 0;
        for (std::size_t i = 0; i < in.points.size(); ++i) {
            Pt p;
            if (!c.to_image(in.points[i].road, p)) { error = "the measured points are not on one road plane"; return std::nullopt; }
            const double d = std::hypot(p.x - in.points[i].image.x, p.y - in.points[i].image.y);
            sum += d * d;
            if (d > worst) { worst = d; which = i; }
        }
        c.find_up(in.points);
        c.error_px = std::sqrt(sum / in.points.size());
        if (c.error_px > in.frame_w * 0.006) {
            char msg[160];
            std::snprintf(msg, sizeof(msg), "the measured points disagree by %.0f px on average (point %zu is worst, %.0f px); "
                          "check its distances", c.error_px, which + 1, worst);
            error = msg;
            return std::nullopt;
        }
        return c;
    }

    Pt to_road(Pt px) const {
        const Pt u = undistort(px);
        const auto& g = inv_;
        const double w = g[6] * u.x + g[7] * u.y + g[8];
        return {(g[0] * u.x + g[1] * u.y + g[2]) / w, (g[3] * u.x + g[4] * u.y + g[5]) / w};
    }

    // Where a point `height` metres above a road position appears. False if it is
    // behind the camera.
    bool to_image(Pt road, Pt& px, double height = 0) const {
        const double w = h_[6] * road.x + h_[7] * road.y + h_[8] + up_[2] * height;
        if (w < 1e-6) return false;
        const double x = (h_[0] * road.x + h_[1] * road.y + h_[2] + up_[0] * height) / w;
        const double y = (h_[3] * road.x + h_[4] * road.y + h_[5] + up_[1] * height) / w;
        const double r2 = x * x + y * y, disc = 1 - 4 * k_ * r2;
        if (disc < 0) return false;
        const double s = 2 / (1 + std::sqrt(disc));   // distorted / undistorted radius
        px = {cx_ + x * s * r_, cy_ + y * s * r_};
        return true;
    }

    double error_px = 0;   // rms distance between marked and fitted points
    double lens() const { return k_; }

private:
    Pt undistort(Pt p) const {
        const double x = (p.x - cx_) / r_, y = (p.y - cy_) / r_, d = 1 + k_ * (x * x + y * y);
        return {x / d, y / d};
    }

    // Road -> undistorted image homography by linear least squares, both sides
    // normalised, scaled so that points in front of the camera have w > 0.
    bool fit_plane(const std::vector<PointPair>& pts) {
        const double n = static_cast<double>(pts.size());
        Pt mr, mi; double sr = 0, si = 0;
        std::vector<Pt> u;
        for (const auto& p : pts) {
            u.push_back(undistort(p.image));
            mr.x += p.road.x / n; mr.y += p.road.y / n; mi.x += u.back().x / n; mi.y += u.back().y / n;
        }
        for (std::size_t i = 0; i < pts.size(); ++i) {
            sr += std::hypot(pts[i].road.x - mr.x, pts[i].road.y - mr.y) / n;
            si += std::hypot(u[i].x - mi.x, u[i].y - mi.y) / n;
        }
        if (sr < 1e-9 || si < 1e-9) return false;
        std::vector<Pt> road;
        for (const auto& p : pts) road.push_back({(p.road.x - mr.x) / sr, (p.road.y - mr.y) / sr});
        const auto ring = detail::hull(road);
        double area = 0;
        for (std::size_t i = 1; i + 1 < ring.size(); ++i) area += detail::cross(ring[0], ring[i], ring[i + 1]) / 2;
        if (ring.size() < 4 || area < 0.05) return false;   // a line, or too thin a strip
        std::vector<double> A(64, 0), b(8, 0);
        for (std::size_t i = 0; i < pts.size(); ++i) {
            const double X = road[i].x, Y = road[i].y, x = (u[i].x - mi.x) / si, y = (u[i].y - mi.y) / si;
            const double rows[2][9] = {{X, Y, 1, 0, 0, 0, -x * X, -x * Y, x}, {0, 0, 0, X, Y, 1, -y * X, -y * Y, y}};
            for (const auto& r : rows)
                for (int p = 0; p < 8; ++p) {
                    b[p] += r[p] * r[8];
                    for (int q = 0; q < 8; ++q) A[p * 8 + q] += r[p] * r[q];
                }
        }
        if (!detail::solve_linear(A, b, 8)) return false;
        // h = denormalise(image) * b * normalise(road)
        const double m[9] = {si * b[0] + mi.x * b[6], si * b[1] + mi.x * b[7], si * b[2] + mi.x,
                             si * b[3] + mi.y * b[6], si * b[4] + mi.y * b[7], si * b[5] + mi.y, b[6], b[7], 1};
        for (int r = 0; r < 3; ++r) {
            h_[r * 3] = m[r * 3] / sr; h_[r * 3 + 1] = m[r * 3 + 1] / sr;
            h_[r * 3 + 2] = m[r * 3 + 2] - (m[r * 3] * mr.x + m[r * 3 + 1] * mr.y) / sr;
        }
        const auto& h = h_;
        inv_ = {h[4] * h[8] - h[5] * h[7], h[2] * h[7] - h[1] * h[8], h[1] * h[5] - h[2] * h[4],
                h[5] * h[6] - h[3] * h[8], h[0] * h[8] - h[2] * h[6], h[2] * h[3] - h[0] * h[5],
                h[3] * h[7] - h[4] * h[6], h[1] * h[6] - h[0] * h[7], h[0] * h[4] - h[1] * h[3]};
        return true;
    }

    // The image of a vertical metre. The two road axes are at right angles and equally
    // long in reality, which gives the focal length and with it the third axis. Left
    // at zero (everything flat on the road) when the view does not determine it.
    void find_up(const std::vector<PointPair>& pts) {
        const auto& h = h_;
        const double a1 = h[0] * h[1] + h[3] * h[4], b1 = -h[6] * h[7];
        const double a2 = h[0] * h[0] + h[3] * h[3] - h[1] * h[1] - h[4] * h[4], b2 = h[7] * h[7] - h[6] * h[6];
        const double q = (2 * a1 * 2 * b1 + a2 * b2) / (4 * a1 * a1 + a2 * a2);   // 1 / focal^2, in half frame widths
        if (!(q > 0.01 && q < 25)) return;                                        // 11 to 157 degrees across
        const double g = std::sqrt(q);
        const double u[3] = {h[0] * g, h[3] * g, h[6]}, v[3] = {h[1] * g, h[4] * g, h[7]};
        const double scale = std::sqrt((u[0] * u[0] + u[1] * u[1] + u[2] * u[2] + v[0] * v[0] + v[1] * v[1] + v[2] * v[2]) / 2);
        up_ = {(u[1] * v[2] - u[2] * v[1]) / scale / g, (u[2] * v[0] - u[0] * v[2]) / scale / g, (u[0] * v[1] - u[1] * v[0]) / scale};
        // The cross product's sign depends on which way round the owner's axes run.
        Pt m, ground, raised;
        for (const auto& p : pts) { m.x += p.road.x / pts.size(); m.y += p.road.y / pts.size(); }
        if (!to_image(m, ground) || !to_image(m, raised, 0.5)) { up_ = {}; return; }
        if (raised.y > ground.y) for (double& c : up_) c = -c;
    }

    // Squared pixels by which lines bend and points miss, for the current lens value.
    double misfit(const CalibrationInput& in) {
        double sum = 0;
        for (const auto& line : in.straight_lines) {
            if (line.size() < 3) continue;
            Pt m; std::vector<Pt> u;
            for (const Pt& p : line) { u.push_back(undistort(p)); m.x += u.back().x / line.size(); m.y += u.back().y / line.size(); }
            double xx = 0, xy = 0, yy = 0;
            for (const Pt& p : u) { xx += (p.x - m.x) * (p.x - m.x); xy += (p.x - m.x) * (p.y - m.y); yy += (p.y - m.y) * (p.y - m.y); }
            const double a = 0.5 * std::atan2(2 * xy, xx - yy);
            const double len = std::hypot(u.back().x - u.front().x, u.back().y - u.front().y);
            const double px = std::hypot(line.back().x - line.front().x, line.back().y - line.front().y);
            for (const Pt& p : u) {
                const double d = (-(p.x - m.x) * std::sin(a) + (p.y - m.y) * std::cos(a)) * px / std::max(len, 1e-9);
                sum += d * d;
            }
        }
        if (in.points.size() > 4) {
            if (!fit_plane(in.points)) return std::numeric_limits<double>::infinity();
            for (const auto& p : in.points) {
                Pt q;
                if (!to_image(p.road, q)) return std::numeric_limits<double>::infinity();
                sum += (q.x - p.image.x) * (q.x - p.image.x) + (q.y - p.image.y) * (q.y - p.image.y);
            }
        }
        return sum;
    }

    double cx_ = 0, cy_ = 0, r_ = 1, k_ = 0;   // division model: undistorted = distorted / (1 + k r^2)
    std::array<double, 9> h_{}, inv_{};        // road -> undistorted image, and back
    std::array<double, 3> up_{};               // what one metre of height adds to h_ * road
    friend class Meter;
    double frame_w() const { return cx_ * 2; }
    double frame_h() const { return cy_ * 2; }
};

struct Settings {
    std::vector<Pt> zone;               // image polygon to measure in; empty = around the calibration points
    int min_frames = 6;
    double min_distance_m = 3;
    double max_margin_pct = 15;         // wider than this and the reading is dropped
    double calibration_error_pct = 3;   // how well the road distances themselves are known
    double bottom_error = 0.004;       // how far box bottoms sit from the tyres, as a share of the frame width
};

struct Reading {
    int track_id = 0;
    std::string label;
    uint64_t pts_usec = 0;      // last frame of the pass
    double kmh = 0, margin_kmh = 0;
    double length_m = 0, distance_m = 0;
    bool forward = true;        // towards increasing road x
    int frames = 0;
};

enum class Outcome { Measured, TooFewFrames, TooShort, Blocked, Uncertain, kCount };

// Collects the boxes of each tracked vehicle while it is in the zone and turns the
// pass into one reading when it leaves.
class Meter {
public:
    Meter(Calibration cal, const std::vector<PointPair>& points, Settings set) : cal_(std::move(cal)), set_(std::move(set)) {
        if (set_.zone.size() < 3) {
            std::vector<Pt> p;
            for (const auto& q : points) p.push_back(q.image);
            set_.zone = detail::hull(p);
        }
    }

    void add(int track, const std::string& label, uint64_t pts_usec, Box b, double frame_w, double frame_h) {
        const int64_t pts = signed_time(pts_usec);
        const double W = cal_.frame_w(), H = cal_.frame_h();
        if (frame_w > 0 && frame_h > 0) {
            b.x *= W / frame_w; b.w *= W / frame_w; b.y *= H / frame_h; b.h *= H / frame_h;
        }
        const double bottom = b.y + b.h, right = b.x + b.w;
        auto it = tracks_.find(track);
        if (it != tracks_.end() && pts < it->second.last_seen) {   // the clock restarted
            tracks_.erase(it);
            it = tracks_.end();
        }
        const bool in = detail::inside(set_.zone, {b.x + b.w / 2, bottom});
        if (it == tracks_.end()) {
            if (!in) return;
            it = tracks_.emplace(track, Track{}).first;
        }
        Track& t = it->second;
        t.last_seen = pts;
        if (!in || t.done) return;
        // An edge on the frame border, or outside the zone, is not the vehicle's own.
        Sample s;
        s.pts = pts; s.left = b.x; s.right = right; s.bottom = bottom;
        s.has_bottom = bottom < H * 0.995;
        s.has_left = s.has_bottom && b.x > W * 0.004 && detail::inside(set_.zone, {b.x, bottom});
        s.has_right = s.has_bottom && right < W * 0.996 && detail::inside(set_.zone, {right, bottom});
        t.samples.push_back(s);
        t.last_in = pts;
        t.labels[label]++;
        // A vehicle that waits in the zone keeps only its recent past.
        while (t.samples.front().pts + kKeepUsec < pts) t.samples.erase(t.samples.begin());
    }

    // Readings for vehicles that have left the zone by `now`.
    std::vector<Reading> finish(uint64_t now_usec) {
        const int64_t now = signed_time(now_usec);
        std::vector<Reading> out;
        for (auto it = tracks_.begin(); it != tracks_.end();) {
            Track& t = it->second;
            if (!t.done && (now > t.last_in + kGoneUsec || now + kKeepUsec < t.last_in)) close(it->first, t, out);
            // Remember a finished track while it is still around, so it reports once.
            if (t.done && (now > t.last_seen + kForgetUsec || now + kKeepUsec < t.last_seen)) it = tracks_.erase(it);
            else ++it;
        }
        return out;
    }

    std::vector<Reading> finish_all() {
        std::vector<Reading> out;
        for (auto& [id, t] : tracks_) if (!t.done) close(id, t, out);
        return out;
    }

    int count(Outcome o) const { return counts_[static_cast<std::size_t>(o)]; }

private:
    // Frame times are unsigned, yet a clip can start before zero; such times arrive
    // as huge numbers. Signed, and capped so that sums cannot overflow, they order properly.
    static int64_t signed_time(uint64_t t) {
        constexpr int64_t cap = std::numeric_limits<int64_t>::max() / 4;
        return std::clamp(static_cast<int64_t>(t), -cap, cap);
    }

    static constexpr int64_t kGoneUsec = 700000, kKeepUsec = 15000000, kForgetUsec = 30000000;

    struct Sample {
        int64_t pts = 0;
        double left = 0, right = 0, bottom = 0;
        bool has_left = false, has_right = false, has_bottom = false;
    };
    struct Track {
        std::vector<Sample> samples;
        std::map<std::string, int> labels;
        int64_t last_in = 0, last_seen = 0;
        bool done = false;
    };
    struct Edges { double left, right, bottom; bool ok; };

    // Image extent of a vehicle standing on the road at `p`, heading along `u`.
    Edges extent(Pt p, Pt u, double length, double width) const {
        Edges e{1e12, -1e12, -1e12, true};
        // Half-lengths and half-widths: the body has rounded corners and is widest about
        // half a metre up, the tyres touch the road.
        static constexpr double body[2][2] = {{.5, .36}, {.43, .5}}, tyre[2] = {.3, .47}, body_height = 0.5;
        auto at = [&](double a, double c, bool ground) {
            Pt q;
            if (!cal_.to_image({p.x + u.x * a * length - u.y * c * width, p.y + u.y * a * length + u.x * c * width}, q, ground ? 0 : body_height)) { e.ok = false; return; }
            if (ground) e.bottom = std::max(e.bottom, q.y);
            else { e.left = std::min(e.left, q.x); e.right = std::max(e.right, q.x); }
        };
        for (int i = 0; i < 4; ++i) {
            const double a = i & 1 ? 1 : -1, c = i & 2 ? 1 : -1;
            for (const auto& b : body) at(a * b[0], c * b[1], false);
            at(a * tyre[0], c * tyre[1], true);
        }
        return e;
    }

    static std::pair<double, double> usual_size(const std::string& label) {
        if (label == "bus") return {11, 2.5};
        if (label == "truck") return {6, 2.1};
        if (label == "motorcycle") return {2.1, 0.8};
        if (label == "bicycle") return {1.8, 0.6};
        return {4.5, 1.8};
    }

    void close(int id, Track& t, std::vector<Reading>& out) {
        t.done = true;
        Reading r;
        r.track_id = id;
        const Outcome o = measure(t, r);
        counts_[static_cast<std::size_t>(o)]++;
        if (o == Outcome::Measured) out.push_back(std::move(r));
        t.samples.clear();
        t.samples.shrink_to_fit();
    }

    Outcome measure(const Track& t, Reading& r) const {
        auto S = t.samples;
        const int n = static_cast<int>(S.size());
        if (n < set_.min_frames) return Outcome::TooFewFrames;

        // Start from a straight line through the bottom centres.
        const int64_t t0 = S[n / 2].pts;
        auto time = [&](const Sample& s) { return static_cast<double>(s.pts - t0) / 1e6; };
        double st = 0, stt = 0; Pt sp, stp;
        for (const auto& s : S) {
            const double ts = time(s);
            const Pt p = cal_.to_road({(s.left + s.right) / 2, s.bottom});
            st += ts; stt += ts * ts; sp.x += p.x; sp.y += p.y; stp.x += ts * p.x; stp.y += ts * p.y;
        }
        const double den = n * stt - st * st, span = time(S.back()) - time(S.front());
        if (den <= 0) return Outcome::TooFewFrames;
        const Pt v0{(n * stp.x - st * sp.x) / den, (n * stp.y - st * sp.y) / den};
        if (std::hypot(v0.x, v0.y) * span < set_.min_distance_m) return Outcome::TooShort;

        const auto label = std::max_element(t.labels.begin(), t.labels.end(),
                                            [](const auto& a, const auto& b) { return a.second < b.second; })->first;
        const auto size = usual_size(label);
        const double L0 = size.first, W0 = size.second;

        // x = position at t0, velocity, length, width. The sizes are held near the
        // usual ones, which matters only at angles where the boxes do not show them.
        double noise = 4;   // px, refined from the fit itself
        auto residuals = [&](const std::vector<double>& x, std::vector<double>& e) {
            e.clear();
            const double v = std::max(std::hypot(x[2], x[3]), 1e-6);
            const Pt u{x[2] / v, x[3] / v};
            for (const auto& s : S) {
                const double ts = time(s);
                const Edges g = extent({x[0] + x[2] * ts, x[1] + x[3] * ts}, u, x[4], x[5]);
                auto push = [&](bool has, double seen, double want) { e.push_back(!has ? 0 : g.ok ? (seen - want) / noise : 1e3); };
                push(s.has_left, s.left, g.left);
                push(s.has_right, s.right, g.right);
                push(s.has_bottom, s.bottom, g.bottom);
            }
            e.push_back((x[4] - L0) / (0.3 * L0));
            e.push_back((x[5] - W0) / (0.08 * W0));
        };
        std::vector<double> x{(sp.x - v0.x * st) / n, (sp.y - v0.y * st) / n, v0.x, v0.y, L0, W0};
        const std::vector<double> step{1e-3, 1e-3, 1e-3, 1e-3, 1e-3, 1e-3};
        detail::FitResult fit;
        std::vector<double> e;
        auto refit = [&] {
            fit = detail::least_squares(residuals, x, step);
            if (!fit.ok) return Outcome::Uncertain;
            x = fit.x;
            residuals(x, e);
            std::vector<double> a;
            for (std::size_t i = 0; i + 2 < e.size(); ++i) if (e[i] != 0) a.push_back(std::abs(e[i]) * noise);
            if (static_cast<int>(a.size()) < 2 * set_.min_frames) return Outcome::TooFewFrames;
            noise = std::max(1.4826 * detail::median(a), 0.5);
            return Outcome::Measured;
        };
        // The first fits lean towards any hidden stretch, so only the last one may
        // decide that too much was hidden.
        bool trusted = true;
        for (int round = 0; round < 6; ++round) {
            if (const Outcome o = refit(); o != Outcome::Measured) return o;
            if (!round || round == 5) continue;
            trusted = drop_hidden_edges(t.samples, S, time, x);
            // A hidden stretch can squash the body to nothing, and the fit cannot climb
            // back out of that by itself.
            x[4] = L0; x[5] = W0;
        }
        if (!trusted) return Outcome::Blocked;
        if (!(x[5] > 0.5 * W0 && x[5] < 2 * W0 && x[4] > 0.4 * L0)) return Outcome::Uncertain;

        const double v = std::hypot(x[2], x[3]);
        const Pt u{x[2] / v, x[3] / v};
        const double var = u.x * u.x * fit.cov[2 * 6 + 2] + 2 * u.x * u.y * fit.cov[2 * 6 + 3] + u.y * u.y * fit.cov[3 * 6 + 3];
        // Box errors in neighbouring frames are alike, so they average out more
        // slowly than the fit assumes: count them as twice the size.
        const double fit_err = 2 * 2 * std::sqrt(std::max(var, 0.0)), cal_err = v * set_.calibration_error_pct / 100;
        // The box bottom places the vehicle across the road. Detectors draw it a little
        // above the tyres, or down on a hard shadow, the same way for the whole pass, so
        // it does not average out: see how much the speed moves if it is off by that much.
        for (auto& s : S) s.bottom += set_.bottom_error * cal_.frame_w();
        const auto moved = detail::least_squares(residuals, x, step);
        if (!moved.ok) return Outcome::Uncertain;
        const double bottom_err = std::abs(std::hypot(moved.x[2], moved.x[3]) - v);
        const double margin = std::sqrt(fit_err * fit_err + cal_err * cal_err + bottom_err * bottom_err);
        if (v * span < set_.min_distance_m) return Outcome::TooShort;
        if (!(margin <= v * set_.max_margin_pct / 100)) return Outcome::Uncertain;

        r.label = label;
        r.pts_usec = static_cast<uint64_t>(S.back().pts);
        r.kmh = v * 3.6; r.margin_kmh = margin * 3.6;
        r.length_m = x[4]; r.distance_m = v * span;
        r.forward = u.x >= 0;
        r.frames = n;
        return Outcome::Measured;
    }

    // Something at the roadside (a pole, a parked car) can hide one end of the vehicle
    // for part of the pass: the box edge then sits on that thing instead. So follow
    // each end alone, believe the one that explains more of the pass, and drop the
    // edges that contradict it. Moves `x` to that end's motion. False when so much of
    // an end was hidden that the rest is not worth trusting.
    template <class T>
    bool drop_hidden_edges(const std::vector<Sample>& all, std::vector<Sample>& S, T&& time, std::vector<double>& x) const {
        const double v = std::hypot(x[2], x[3]);
        const Pt u{x[2] / v, x[3] / v};
        const int n = static_cast<int>(all.size());
        auto miss = [&](const Sample& s, int side, double a, double b) {
            const double along = a + b * time(s);
            const Edges g = extent({x[0] + u.x * along, x[1] + u.y * along}, u, x[4], x[5]);
            return g.ok ? (side ? s.right - g.right : s.left - g.left) : 1e6;
        };
        auto has = [](const Sample& s, int side) { return side ? s.has_right : s.has_left; };

        int kept[2] = {0, 0}, seen[2] = {0, 0};
        for (const auto& s : all) { seen[0] += s.has_left; seen[1] += s.has_right; }
        const int enough = std::max(4, set_.min_frames / 2);
        struct Motion { double along = 0, speed = 0, noise = 0; };
        std::optional<Motion> ends[2];
        for (int side = 0; side < 2; ++side) {
            if (seen[side] < enough) continue;
            double noise = 4;
            std::vector<double> q{0, v};
            for (int round = 0; round < 3; ++round) {
                const auto fit = detail::least_squares([&](const std::vector<double>& p, std::vector<double>& e) {
                    e.clear();
                    for (const auto& s : all) if (has(s, side)) e.push_back(miss(s, side, p[0], p[1]) / noise);
                }, q, {1e-3, 1e-3});
                if (!fit.ok) break;
                q = fit.x;
                double sum = 0;
                for (const auto& s : all) if (has(s, side)) sum += std::min(std::abs(miss(s, side, q[0], q[1])), 1e4);
                noise = std::max(1.25 * sum / seen[side], 1.0);   // mean, not median: a hidden stretch must count
            }
            ends[side] = Motion{q[0], q[1], noise};
        }
        // Judge both by the scatter of the cleaner end. Its own would let a partly
        // hidden end, which scatters widely, excuse everything.
        double limit = std::numeric_limits<double>::infinity();
        for (const auto& m : ends) if (m) limit = std::min(limit, std::max(4 * m->noise, cal_.frame_w() * 0.002));
        int best = -1, side = -1;
        double along = 0, speed = v;
        for (int i = 0; i < 2; ++i) {
            const auto& m = ends[i];
            if (!m) continue;
            int good = 0;
            for (const auto& s : all)
                for (int k = 0; k < 2; ++k) good += has(s, k) && std::abs(miss(s, k, m->along, m->speed)) < limit;
            if (good > best) { best = good; side = i; along = m->along; speed = m->speed; }
        }
        if (best < 0) return true;   // neither end seen for long: the margin has to speak for it

        for (int i = 0; i < n; ++i)
            for (int k = 0; k < 2; ++k) {
                const bool keep = has(all[i], k) && std::abs(miss(all[i], k, along, speed)) < limit;
                (k ? S[i].has_right : S[i].has_left) = keep;
                kept[k] += keep;
            }
        x[0] += u.x * along; x[1] += u.y * along;
        x[2] = u.x * speed; x[3] = u.y * speed;
        // The end being followed has to be clean itself, and the other has to back it
        // up for a fair part of the pass.
        const int other = 1 - side;
        return kept[side] >= 0.85 * seen[side] && (seen[other] < enough || kept[other] >= 0.4 * seen[other]);
    }

    Calibration cal_;
    Settings set_;
    std::map<int, Track> tracks_;
    std::array<int, static_cast<std::size_t>(Outcome::kCount)> counts_{};
};

}  // namespace zm::speed
