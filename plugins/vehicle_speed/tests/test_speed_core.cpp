#include "sim_camera.hpp"
#include "speed_core.hpp"

#include <gtest/gtest.h>

#include <cstdio>

using namespace zm::speed;

namespace {

struct Site {
    sim::Camera cam;
    double x0, x1;                       // measured stretch along the road
    double near_y = 5, far_y = 14;       // road edges, metres from the camera
};

Meter meter_for(const Site& s, Settings set = {}) {
    const auto in = sim::calibration(s.cam, s.x0, s.x1, s.near_y, s.far_y);
    std::string err;
    auto cal = Calibration::solve(in, err);
    EXPECT_TRUE(cal) << err;
    return Meter(cal ? *cal : Calibration{}, in.points, set);
}

std::vector<Reading> measure(Meter& m, const sim::Camera& c, const std::vector<sim::Seen>& seen, int id = 1) {
    for (const auto& s : seen) m.add(id, "car", s.pts, s.box, c.w, c.h);
    return m.finish_all();
}

sim::Camera camera(double angle, double height = 3, double tilt = 8, bool wide = true) {
    sim::Camera c;
    c.angle_deg = angle; c.height = height; c.tilt_deg = tilt; c.wide_lens = wide;
    if (!wide) c.hfov_deg = 80;
    return c;
}

}  // namespace

TEST(Calibration, MapsImageToRoadThroughAWideLens) {
    const Site s{camera(40), 0, 16};
    std::string err;
    const auto cal = Calibration::solve(sim::calibration(s.cam, s.x0, s.x1, s.near_y, s.far_y, 0.5), err);
    ASSERT_TRUE(cal) << err;
    for (double x : {3.0, 8.0, 14.0})
        for (double y : {6.0, 9.0, 13.0}) {
            Pt px, back;
            ASSERT_TRUE(s.cam.project(x, y, 0, px));
            const Pt r = cal->to_road(px);
            EXPECT_NEAR(r.x, x, 0.15) << x << "," << y;
            EXPECT_NEAR(r.y, y, 0.15) << x << "," << y;
            ASSERT_TRUE(cal->to_image(r, back));
            EXPECT_NEAR(back.x, px.x, 0.01);
            EXPECT_NEAR(back.y, px.y, 0.01);
        }
}

TEST(Calibration, FourPointsAloneAreEnoughForAnOrdinaryLens) {
    const sim::Camera c = camera(20, 3, 8, /*wide=*/false);
    CalibrationInput in;
    in.frame_w = c.w; in.frame_h = c.h;
    for (Pt r : {Pt{-4, 5}, Pt{6, 5}, Pt{10, 14}, Pt{-5, 14}}) {
        Pt p;
        ASSERT_TRUE(c.project(r.x, r.y, 0, p));
        in.points.push_back({p, r});
    }
    std::string err;
    const auto cal = Calibration::solve(in, err);
    ASSERT_TRUE(cal) << err;
    Pt p;
    ASSERT_TRUE(c.project(2, 9, 0, p));
    EXPECT_NEAR(cal->to_road(p).x, 2, 0.01);
    EXPECT_NEAR(cal->to_road(p).y, 9, 0.01);
}

TEST(Calibration, RefusesInputThatCannotWork) {
    const sim::Camera c = camera(20);
    auto in = sim::calibration(c, -5, 10, 5, 14);
    std::string err;

    auto three = in;
    three.points.resize(3);
    EXPECT_FALSE(Calibration::solve(three, err));
    EXPECT_NE(err.find("4"), std::string::npos) << err;

    auto in_a_row = in;   // everything along one kerb says nothing about depth
    in_a_row.points.clear();
    for (double x : {-4.0, 0.0, 4.0, 8.0}) {
        Pt p;
        ASSERT_TRUE(c.project(x, 5, 0, p));
        in_a_row.points.push_back({p, {x, 5}});
    }
    EXPECT_FALSE(Calibration::solve(in_a_row, err));

    auto mistyped = in;   // one distance measured or typed wrongly
    mistyped.points[1].road.x += 6;
    EXPECT_FALSE(Calibration::solve(mistyped, err));
    EXPECT_NE(err.find("point"), std::string::npos) << err;
}

// The question this plugin has to answer: does it work whatever the camera's angle to the road?
struct AngleCase { double angle, height, tilt, x0, x1, tolerance_pct; };
class AnyAngle : public ::testing::TestWithParam<AngleCase> {};

TEST_P(AnyAngle, MeasuresBothDirectionsWithinTheStatedMargin) {
    const auto a = GetParam();
    const Site s{camera(a.angle, a.height, a.tilt), a.x0, a.x1};
    for (bool towards_plus : {true, false})
        for (double kmh : {30.0, 50.0, 80.0}) {
            Meter m = meter_for(s);
            sim::Pass p;
            p.kmh = kmh;
            p.lane_y = towards_plus ? 11.5 : 7.5;
            p.x_from = towards_plus ? a.x0 - 25 : a.x1 + 25;
            p.x_to = towards_plus ? a.x1 + 25 : a.x0 - 25;
            const auto r = measure(m, s.cam, sim::drive(s.cam, p));
            ASSERT_EQ(r.size(), 1u) << kmh << (towards_plus ? " +" : " -");
            printf("  angle %2.0f  %2.0f km/h %s -> %.1f +/- %.1f  (%d frames over %.1f m, length %.1f)\n", a.angle, kmh,
                   towards_plus ? "+" : "-", r[0].kmh, r[0].margin_kmh, r[0].frames, r[0].distance_m, r[0].length_m);
            EXPECT_NEAR(r[0].kmh, kmh, r[0].margin_kmh);
            EXPECT_NEAR(r[0].kmh, kmh, kmh * a.tolerance_pct / 100);
            EXPECT_EQ(r[0].forward, towards_plus);
        }
}

INSTANTIATE_TEST_SUITE_P(Angles, AnyAngle, ::testing::Values(
    AngleCase{0, 3, 8, -8, 8, 2.5},          // straight across the road
    AngleCase{-35, 2, 3, -16, 3, 2.5},       // low and to one side, like the front gate
    AngleCase{45, 3, 8, 2, 20, 2.5},
    AngleCase{65, 4, 10, 8, 30, 2.5},
    AngleCase{85, 5, 12, 12, 40, 2.5}));     // looking along the road, cars coming almost straight on

// Detectors draw the bottom of the box above the tyres, or down on a hard shadow, for
// the whole pass. On the front gate recordings that was 5 to 15 px of 3840.
TEST(Meter, MarginCoversABoxBottomThatIsOffForTheWholePass) {
    const Site s{camera(40, 1.9, 4), 0, 16};   // low, so a few pixels are a long way across the road
    sim::Pass p;
    p.lane_y = 11;
    for (double share : {-0.0035, 0.0035}) {
        Meter m = meter_for(s);
        auto boxes = sim::drive(s.cam, p);
        for (auto& f : boxes) f.box.h += share * s.cam.w;
        const auto r = measure(m, s.cam, boxes);
        ASSERT_EQ(r.size(), 1u);
        printf("  box bottom off by %+.2f%% of the frame -> %.1f +/- %.1f\n", share * 100, r[0].kmh, r[0].margin_kmh);
        EXPECT_NEAR(r[0].kmh, p.kmh, r[0].margin_kmh) << share;
        EXPECT_LT(r[0].margin_kmh, 0.12 * p.kmh);
    }
}

TEST(Meter, WorksWithVehiclesOfOtherSizes) {
    const Site s{camera(30), 0, 16};
    for (sim::Vehicle v : {sim::Vehicle{3.6, 1.65, 1.5}, sim::Vehicle{5.4, 1.95, 1.9}}) {
        Meter m = meter_for(s);
        sim::Pass p;
        p.vehicle = v;
        const auto r = measure(m, s.cam, sim::drive(s.cam, p));
        ASSERT_EQ(r.size(), 1u);
        EXPECT_NEAR(r[0].kmh, 50, 2.0);
        EXPECT_NEAR(r[0].length_m, v.length, 0.5);
    }
}

TEST(Meter, ScalesBoxesDetectedOnASmallerStream) {
    const Site s{camera(30), 0, 16};
    Meter m = meter_for(s);
    for (const auto& q : sim::drive(s.cam, {}))
        m.add(1, "car", q.pts, {q.box.x / 3, q.box.y / 3, q.box.w / 3, q.box.h / 3}, 1280, 720);
    const auto r = m.finish_all();
    ASSERT_EQ(r.size(), 1u);
    EXPECT_NEAR(r[0].kmh, 50, 2.0);
}

TEST(Meter, SaysNothingAboutAParkedCar) {
    const Site s{camera(30), 0, 16};
    Meter m = meter_for(s);
    zm::speed::Box b;
    ASSERT_TRUE(sim::box_of(s.cam, {}, 8, 7, b));
    for (int i = 0; i < 2000; ++i) {
        const double j = (i % 5) - 2;
        m.add(1, "car", 1000000ull + i * 40000ull, {b.x + j, b.y - j, b.w, b.h}, s.cam.w, s.cam.h);
    }
    EXPECT_TRUE(m.finish_all().empty());
    EXPECT_EQ(m.count(Outcome::TooShort), 1);
}

// A parked car at the kerb hides the front of a passing one until it is clear of it.
TEST(Meter, NeverMisreadsAPassWithOneEndPartlyHidden) {
    const Site s{camera(-30), -14, 4};
    int measured = 0, dropped = 0;
    for (double hidden_from = -13; hidden_from <= 0; hidden_from += 0.5)
        for (unsigned seed = 1; seed <= 4; ++seed) {
            Meter m = meter_for(s);
            sim::Pass p;
            p.x_from = 30; p.x_to = -40; p.lane_y = 8; p.seed = seed;
            Pt edge;                                   // nothing left of this is visible
            ASSERT_TRUE(s.cam.project(hidden_from, 8, 0, edge));
            std::vector<sim::Seen> cut;
            for (auto q : sim::drive(s.cam, p)) {
                const double r = q.box.x + q.box.w;
                if (r - edge.x < 60) continue;
                q.box.x = std::max(q.box.x, edge.x);
                q.box.w = r - q.box.x;
                cut.push_back(q);
            }
            const auto r = measure(m, s.cam, cut);
            if (r.empty()) { ++dropped; continue; }
            ++measured;
            EXPECT_NEAR(r[0].kmh, 50, r[0].margin_kmh) << "hidden from " << hidden_from << " m, seed " << seed;
        }
    EXPECT_GT(measured, 20);   // a little hidden is fine
    EXPECT_GT(dropped, 10);    // a lot is not
}

TEST(Meter, ShrugsOffAFewBadBoxes) {
    const Site s{camera(30), 0, 16};
    Meter m = meter_for(s);
    auto seen = sim::drive(s.cam, {});
    for (std::size_t i = 5; i < seen.size(); i += 9) seen[i].box.w *= 1.5;
    const auto r = measure(m, s.cam, seen);
    ASSERT_EQ(r.size(), 1u);
    EXPECT_NEAR(r[0].kmh, 50, 2.5);
}

// Times are unsigned, and a clip can start a little before zero: those first frames
// then carry huge numbers that wrap round to small ones.
TEST(Meter, CopesWithTimesThatStartBelowZero) {
    const Site s{camera(30), 0, 16};
    Meter m = meter_for(s);
    auto seen = sim::drive(s.cam, {});
    const uint64_t shift = seen[seen.size() / 2].pts;
    std::vector<Reading> r;
    for (auto& q : seen) {
        q.pts -= shift;
        m.add(1, "car", q.pts, q.box, s.cam.w, s.cam.h);
        for (auto& x : m.finish(q.pts)) r.push_back(x);
    }
    for (auto& x : m.finish_all()) r.push_back(x);
    ASSERT_EQ(r.size(), 1u);
    EXPECT_NEAR(r[0].kmh, 50, 1.5);
}

TEST(Meter, ReportsOncePerPassAfterTheVehicleLeaves) {
    const Site s{camera(30), 0, 16};
    Meter m = meter_for(s);
    const auto seen = sim::drive(s.cam, {});
    std::size_t readings = 0;
    for (const auto& q : seen) {
        m.add(1, "car", q.pts, q.box, s.cam.w, s.cam.h);
        readings += m.finish(q.pts).size();
    }
    readings += m.finish(seen.back().pts + 2000000).size();
    EXPECT_EQ(readings, 1u);
    // The same track lingering afterwards is not a second pass.
    for (const auto& q : seen) m.add(1, "car", q.pts + 5000000, q.box, s.cam.w, s.cam.h);
    EXPECT_TRUE(m.finish_all().empty());
}

TEST(Meter, NeedsEnoughFrames) {
    const Site s{camera(30), 0, 16};
    Meter m = meter_for(s);
    sim::Pass p;
    p.fps = 2;
    EXPECT_TRUE(measure(m, s.cam, sim::drive(s.cam, p)).empty());
    EXPECT_EQ(m.count(Outcome::TooFewFrames), 1);
}
