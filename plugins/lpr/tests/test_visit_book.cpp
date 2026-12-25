// Following vehicles as visits. Times are in seconds here, microseconds in the book.
#include "../visit_book.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <vector>

using namespace zm::lpr;

namespace {
uint64_t s(double sec) { return static_cast<uint64_t>(sec * 1e6 + .5); }

Tracked car(int id, float x, float y = 100, float w = 200, float h = 100) {
    return {id, "car", Box{x, y, w, h}};
}

// Boxes and frames together, as they arrive, every 40 ms from `from` to `to`.
template <class At>
void drive(VisitBook& b, double from, double to, At at) {
    for (int i = 0; from + i * .04 <= to + 1e-6; ++i) {
        const double t = from + i * .04;
        b.add_boxes(s(t), {at(t)});
        b.at(s(t));
    }
}
}  // namespace

TEST(VisitBook, BoxesMatchFrameTime) {
    VisitBook b;
    b.add_boxes(s(1), {car(7, 10), car(8, 500)});
    b.add_boxes(s(1.04), {car(7, 20)});
    const auto v = b.at(s(1));
    ASSERT_EQ(v.size(), 2u);
    EXPECT_FLOAT_EQ(v[0].second.x, 10);
    EXPECT_EQ(v[1].first.track_id, 8);
    EXPECT_NE(v[0].first.id, v[1].first.id);
}

TEST(VisitBook, InterpolatesMissingFrame) {
    VisitBook b;
    b.add_boxes(s(1), {car(7, 0)});
    b.add_boxes(s(1.08), {car(7, 80)});
    const auto v = b.at(s(1.04));
    ASSERT_EQ(v.size(), 1u);
    EXPECT_NEAR(v[0].second.x, 40, .1);
}

TEST(VisitBook, NoGuessAcrossLongGap) {
    VisitBook b;
    b.add_boxes(s(1), {car(7, 0)});
    b.add_boxes(s(1.3), {car(7, 80)});
    EXPECT_TRUE(b.at(s(1.15)).empty());
    EXPECT_TRUE(b.at(s(1.32)).empty());   // and none past the newest box
}

TEST(VisitBook, EndsOnFrameTimeWithNoEvents) {
    VisitBook b;
    b.add_boxes(s(1), {car(7, 0)});
    b.at(s(1));
    EXPECT_TRUE(b.take_ended(s(2)).empty());
    ASSERT_EQ(b.take_ended(s(2.1)).size(), 1u);
    EXPECT_TRUE(b.take_ended(s(2.2)).empty());
}

TEST(VisitBook, ReusedTrackIdIsANewVisit) {
    VisitBook b;
    drive(b, 0, 1, [](double) { return car(7, 0); });
    b.add_boxes(s(5), {car(7, 0)});       // nobody asked for ended visits in between
    const auto again = b.at(s(5));
    ASSERT_EQ(again.size(), 1u);
    const auto ended = b.take_ended(s(5));
    ASSERT_EQ(ended.size(), 1u);
    EXPECT_NE(ended[0].id, again[0].first.id);
    EXPECT_EQ(ended[0].last_pts, s(1));
}

TEST(VisitBook, PtsJumpBackClosesVisits) {
    VisitBook b;
    b.add_boxes(s(100), {car(7, 0)});
    const auto before = b.at(s(100));
    b.add_boxes(s(2), {car(7, 0)});
    const auto after = b.at(s(2));
    ASSERT_EQ(after.size(), 1u);
    EXPECT_NE(after[0].first.id, before[0].first.id);
    ASSERT_EQ(b.take_ended(s(2)).size(), 1u);
}

// The video restarts on an empty road: no boxes come to announce it.
TEST(VisitBook, FramesJumpingBackCloseVisits) {
    VisitBook b;
    b.add_boxes(s(100), {car(7, 0)});
    b.at(s(100));
    EXPECT_EQ(b.take_ended(s(2)).size(), 1u);
}

// Boxes run a little ahead of the frames they belong to.
TEST(VisitBook, SlowFramesDoNotCloseVisits) {
    VisitBook b;
    for (int i = 0; i <= 20; ++i) b.add_boxes(s(10 + i * .04), {car(7, 0)});
    EXPECT_EQ(b.at(s(10)).size(), 1u);
    EXPECT_TRUE(b.take_ended(s(10)).empty());
}

TEST(VisitBook, ParkedCarIsRecognisedAgain) {
    VisitBook b;
    drive(b, 0, 10, [](double) { return car(7, 300); });
    ASSERT_EQ(b.take_ended(s(12)).size(), 1u);
    b.add_boxes(s(13), {car(9, 305)});
    const auto v = b.at(s(13));
    ASSERT_EQ(v.size(), 1u);
    EXPECT_TRUE(v[0].first.at_parked_spot);
    EXPECT_FALSE(v[0].first.moved);
}

TEST(VisitBook, CarThatStopsThenParks) {
    VisitBook b;
    drive(b, 0, 10, [](double t) { return car(7, t < 2 ? static_cast<float>(t * 300) : 600); });
    const auto ended = b.take_ended(s(14));
    ASSERT_EQ(ended.size(), 1u);
    EXPECT_TRUE(ended[0].moved);
    b.add_boxes(s(15), {car(9, 600)});
    EXPECT_TRUE(b.at(s(15))[0].first.at_parked_spot);
}

TEST(VisitBook, PassingCarLeavesNoParkedSpot) {
    VisitBook b;
    drive(b, 0, 2, [](double t) { return car(7, static_cast<float>(t * 300)); });
    b.take_ended(s(4));
    b.add_boxes(s(5), {car(9, 600)});
    EXPECT_FALSE(b.at(s(5))[0].first.at_parked_spot);
}

TEST(VisitBook, ParkedCarDrivingOffCounts) {
    VisitBook b;
    drive(b, 0, 10, [](double) { return car(7, 300); });
    b.take_ended(s(12));
    drive(b, 13, 15, [](double t) { return car(9, static_cast<float>(300 + (t - 13) * 300)); });
    const auto left = b.take_ended(s(19));
    ASSERT_EQ(left.size(), 1u);
    EXPECT_TRUE(left[0].at_parked_spot);
    EXPECT_TRUE(left[0].moved);
    b.add_boxes(s(80), {car(10, 300)});   // nothing there for a minute: the place is free
    EXPECT_FALSE(b.at(s(80))[0].first.at_parked_spot);
}

// The tracker's number jumps from the parked car to one passing in front of it.
TEST(VisitBook, NumberTakenByPassingCarLeavesParkedCarParked) {
    VisitBook b;
    drive(b, 0, 200, [](double) { return car(7, 300); });
    drive(b, 200.5, 202.5, [](double t) { return car(9, static_cast<float>(300 + std::max(0., t - 201.5) * 600)); });
    b.take_ended(s(204));
    b.add_boxes(s(204), {car(10, 301)});
    EXPECT_TRUE(b.at(s(204))[0].first.at_parked_spot);
    b.take_ended(s(290));
    b.add_boxes(s(290), {car(11, 301)});   // seen there since, so it had not left
    EXPECT_TRUE(b.at(s(290))[0].first.at_parked_spot);
}

// Two cars wait for a gap in the traffic at the same place, one after the other.
TEST(VisitBook, NextCarWaitingAtTheSamePlaceIsAnotherCar) {
    VisitBook b;
    drive(b, 0, 7, [](double) { return car(7, 300); });
    b.take_ended(s(8.5));
    b.add_boxes(s(18), {car(9, 300)});
    EXPECT_FALSE(b.at(s(18))[0].first.at_parked_spot);
}

TEST(VisitBook, LongParkedCarIsRememberedForAsLong) {
    VisitBook b;
    drive(b, 0, 600, [](double) { return car(7, 300); });
    b.take_ended(s(602));
    b.add_boxes(s(1100), {car(9, 300)});   // a truck stood in front of it
    EXPECT_TRUE(b.at(s(1100))[0].first.at_parked_spot);
}

// On a busy road a parked car is never in view for long before a passing car hides it.
TEST(VisitBook, ParkedCarOftenHiddenIsStillParked) {
    VisitBook b;
    double t = 0;
    const auto glimpse = [&](int id, Tracked box, double sec) {
        drive(b, t, t + sec, [&](double) { box.track_id = id; return box; });
        b.at(s(t + sec + 1.1));
        t += sec + 1.2;
        const auto ended = b.take_ended(s(t));
        EXPECT_EQ(ended.size(), 1u);
        return ended.at(0);
    };
    for (int i = 0; i < 5; ++i) glimpse(10 + i, car(0, 300), 1.5);
    const auto whole = glimpse(20, car(0, 302), .5);
    EXPECT_TRUE(whole.at_parked_spot);
    EXPECT_FALSE(whole.moved);
    const auto front_only = glimpse(21, car(0, 420, 110, 80, 90), .5);
    EXPECT_TRUE(front_only.at_parked_spot);
    EXPECT_FALSE(front_only.moved);
}

// The tracker finds it again under a new number before the old visit is over.
TEST(VisitBook, ParkedCarFoundAgainAtOnceIsTheSameVisit) {
    VisitBook b;
    drive(b, 0, 6, [](double) { return car(7, 300); });
    const auto id = b.at(s(6))[0].first.id;
    b.add_boxes(s(6.3), {car(9, 302)});
    const auto v = b.at(s(6.3));
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].first.id, id);
    EXPECT_FALSE(v[0].first.moved);
}

// A car passing in front hides one side of it, then the other. It hasn't moved,
// and the glimpses of it add up to a parked car.
TEST(VisitBook, StandingCarHalfHiddenByTrafficHasNotMoved) {
    VisitBook b;
    for (int i = 0; i < 12; ++i)
        drive(b, i * 2., i * 2. + .8, [&](double t) {
            const double in = t - i * 2.;
            return in < .5 ? car(10 + i, 300) : car(10 + i, 300, 100, static_cast<float>(200 - (in - .5) * 400));
        });
    const auto ended = b.take_ended(s(25));
    ASSERT_EQ(ended.size(), 12u);
    for (const auto& v : ended) EXPECT_FALSE(v.moved);
    b.add_boxes(s(25.5), {car(40, 301)});
    EXPECT_TRUE(b.at(s(25.5))[0].first.at_parked_spot);
}

// A truck hid most of it when it was first seen standing there.
TEST(VisitBook, ParkedCarFirstSeenInPartHasNotLeftWhenItShowsWhole) {
    VisitBook b;
    drive(b, 0, 8, [](double) { return car(7, 420, 130, 80, 70); });
    b.take_ended(s(11));
    drive(b, 11, 13, [](double t) { return t < 11.5 ? car(8, 420, 130, 80, 70) : car(8, 300); });
    drive(b, 15, 17, [](double) { return car(9, 300); });
    const auto ended = b.take_ended(s(20));
    ASSERT_EQ(ended.size(), 2u);
    for (const auto& v : ended) {
        EXPECT_TRUE(v.at_parked_spot);
        EXPECT_FALSE(v.moved);
    }
}

// Traffic shows its front, then its back, then all of it.
TEST(VisitBook, ParkedCarSeenFromEitherEndIsOneCar) {
    VisitBook b;
    const Tracked parts[] = {car(1, 300, 100, 80), car(1, 420, 100, 80), car(1, 300), car(1, 420, 100, 80), car(1, 300, 100, 80)};
    double t = 0;
    for (const auto& part : parts) {
        drive(b, t, t + 8, [&](double) { return part; });
        t += 10.5;
        b.take_ended(s(t));
    }
    for (int i = 0; i < 5; ++i) {
        drive(b, t, t + 1, [&](double at) { return parts[at - t < .5 ? i : 4 - i]; });
        t += 3;
        for (const auto& v : b.take_ended(s(t))) {
            EXPECT_TRUE(v.at_parked_spot);
            EXPECT_FALSE(v.moved);
        }
    }
}

TEST(VisitBook, CarShowingItsBackThenItsFrontHasNotMoved) {
    VisitBook b;
    drive(b, 0, 6, [](double t) { return t < 2 ? car(1, 420, 100, 80) : t < 4 ? car(1, 300) : car(1, 300, 100, 80); });
    const auto ended = b.take_ended(s(10));
    ASSERT_EQ(ended.size(), 1u);
    EXPECT_FALSE(ended[0].moved);
}

// A queue stood here for a while. Later cars come into view at the same place, from
// behind a tree, and drive on. The next one passing there is not a car still parked.
TEST(VisitBook, CarsPassingWhereAQueueStoodAreNotParked) {
    VisitBook b;
    drive(b, 0, 12, [](double) { return car(1, 1000, 100, 120, 110); });
    int passed = 0;
    for (int i = 0; i < 10; ++i) {
        const double from = 12.5 + i * 2.;
        drive(b, from, from + 1.6, [&](double t) {
            const auto in = static_cast<float>(t - from);
            return car(10 + i, 1000 + (in < .4f ? in * 50 : 20 + (in - .4f) * 900), 100, 120, 110);
        });
        for (const auto& v : b.take_ended(s(from + 1.9))) passed += v.track_id >= 10 && v.moved;
    }
    for (const auto& v : b.take_ended(s(60))) passed += v.track_id >= 10 && v.moved;
    EXPECT_EQ(passed, 10);
}

// Close to the camera a passing car is bigger than the parked one it hides.
TEST(VisitBook, BigCarPassingDoesNotTakeTheParkedPlaceAlong) {
    VisitBook b;
    drive(b, 0, 10, [](double) { return car(1, 1000); });
    for (int i = 0; i <= 50; ++i) {
        const auto x = static_cast<float>(i * 60);
        std::vector<Tracked> boxes{car(2, x, 60, 400, 200)};
        if (x + 400 < 1000 || x > 1200) boxes.push_back(car(1, 1000));
        b.add_boxes(s(10.04 + i * .04), boxes);
        b.at(s(10.04 + i * .04));
    }
    drive(b, 12.08, 14, [](double) { return car(3, 1000); });
    const auto ended = b.take_ended(s(20));
    ASSERT_EQ(ended.size(), 2u);
    for (const auto& v : ended) EXPECT_EQ(v.moved, v.first.w > 300);
}

// One box around the parked car and a passing one, which then moves on.
TEST(VisitBook, ParkedCarStillThereHasNotDrivenOff) {
    VisitBook b;
    drive(b, 0, 10, [](double) { return car(1, 1000); });
    b.take_ended(s(12));
    drive(b, 12.5, 14, [](double t) { return car(2, static_cast<float>(1000 + std::max(0., t - 12.7) * 900)); });
    drive(b, 14.5, 16, [](double) { return car(3, 1000); });
    const auto ended = b.take_ended(s(20));
    ASSERT_EQ(ended.size(), 2u);
    for (const auto& v : ended) EXPECT_FALSE(v.moved);
}

// A box around two cars for a moment doesn't make the parked one bigger, and it
// is still known after traffic hid it for some seconds.
TEST(VisitBook, ParkedPlaceKeepsItsSizeAndIsRemembered) {
    VisitBook b;
    drive(b, 0, 6, [](double) { return car(1, 1000); });
    drive(b, 6.04, 6.6, [](double) { return car(1, 990, 60, 480, 200); });
    drive(b, 7.5, 8, [](double) { return car(2, 1130, 130, 70, 50); });
    drive(b, 16, 17, [](double) { return car(3, 1000); });
    const auto ended = b.take_ended(s(20));
    ASSERT_GE(ended.size(), 2u);
    EXPECT_TRUE(ended.back().at_parked_spot);
    for (const auto& v : ended) EXPECT_FALSE(v.moved);
}

// The first boxes of a big car near the camera cover the place where one parks.
TEST(VisitBook, PassingCarDoesNotSetTheSizeOfAParkedPlace) {
    VisitBook b;
    for (int i = 0; i < 4; ++i)
        drive(b, i * 4., i * 4. + 1.5, [&](double t) { return car(10 + i, static_cast<float>(800 + std::max(0., t - i * 4. - .2) * 1500), 50, 500, 220); });
    b.take_ended(s(16));
    drive(b, 16, 17.5, [](double) { return car(20, 1000); });   // glimpses add up to a parked car
    drive(b, 19, 20.5, [](double) { return car(21, 1000); });
    drive(b, 22, 24.5, [](double) { return car(22, 1000); });
    b.take_ended(s(26));
    drive(b, 26, 27, [](double) { return car(23, 1000, 100, 60, 50); });
    drive(b, 27.04, 28, [](double) { return car(23, 1000); });
    const auto ended = b.take_ended(s(30));
    ASSERT_EQ(ended.size(), 1u);
    EXPECT_TRUE(ended[0].at_parked_spot);
    EXPECT_FALSE(ended[0].moved);
}

// Every time it is seen again adds to how long it is remembered.
TEST(VisitBook, ParkedCarSeenOftenIsRememberedLonger) {
    VisitBook b;
    for (int i = 0; i < 10; ++i) drive(b, i * 8., i * 8. + 6, [](double) { return car(1, 300); });
    b.take_ended(s(80));
    drive(b, 125, 126, [](double) { return car(2, 300); });
    const auto ended = b.take_ended(s(130));
    ASSERT_EQ(ended.size(), 1u);
    EXPECT_TRUE(ended[0].at_parked_spot);
}

// The detector sometimes draws two boxes on one car.
TEST(VisitBook, SecondBoxOnACarIsNotAnotherCar) {
    VisitBook b;
    for (int i = 0; i <= 50; ++i) {
        const auto x = static_cast<float>(i * 20);
        std::vector<Tracked> boxes{car(1, x)};
        if (i % 10 == 5) boxes.push_back(car(2, x + 10, 105, 150, 90));
        b.add_boxes(s(i * .04), boxes);
        b.at(s(i * .04));
    }
    EXPECT_EQ(b.take_ended(s(6)).size(), 1u);
}

TEST(VisitBook, CarsStartingAtOnePlaceLeaveNoParkedSpot) {
    VisitBook b;
    for (int i = 0; i < 20; ++i)
        drive(b, i * 2, i * 2 + 1.5, [&](double t) { return car(10 + i, static_cast<float>(std::max(0., t - i * 2 - .5) * 600)); });
    b.add_boxes(s(41), {car(50, 0)});
    EXPECT_FALSE(b.at(s(41))[0].first.at_parked_spot);
}

// Half of it hidden for a moment is not a car driving off.
TEST(VisitBook, ParkedCarPartlyHiddenHasNotMoved) {
    VisitBook b;
    drive(b, 0, 10, [](double) { return car(7, 300); });
    b.take_ended(s(12));
    drive(b, 13, 15, [](double t) { return t < 14 ? car(9, 300) : car(9, 420, 100, 80); });
    const auto v = b.take_ended(s(17));
    ASSERT_EQ(v.size(), 1u);
    EXPECT_TRUE(v[0].at_parked_spot);
    EXPECT_FALSE(v[0].moved);
}

// It gets smaller without leaving the place where it stood.
TEST(VisitBook, ParkedCarDrivingAwayUpTheRoadCounts) {
    VisitBook b;
    drive(b, 0, 10, [](double) { return car(7, 300, 100, 400, 400); });
    b.take_ended(s(12));
    drive(b, 13, 16, [](double t) {
        const float w = static_cast<float>(400 - (t - 13) * 110);
        return car(9, 500 - w / 2, 100, w, w);
    });
    const auto v = b.take_ended(s(20));
    ASSERT_EQ(v.size(), 1u);
    EXPECT_TRUE(v[0].moved);
}

// Every car is last seen at the same far end of the road.
TEST(VisitBook, CarsFadingAtOnePlaceLeaveNoParkedSpot) {
    VisitBook b;
    for (int i = 0; i < 20; ++i) {
        drive(b, i * 4, i * 4 + 2, [&](double t) { return car(10 + i, static_cast<float>(std::min(1., t - i * 4) * 600)); });
        b.take_ended(s(i * 4 + 3.5));
    }
    b.add_boxes(s(81), {car(50, 600)});
    EXPECT_FALSE(b.at(s(81))[0].first.at_parked_spot);
}

// A parked car on a busy road, with the numbers the tracker gives: each passing
// car hides it, takes over its number, and leaves it to be found under a new one.
TEST(VisitBook, PassingCarsAndAParkedCarSwappingNumbers) {
    VisitBook b;
    std::vector<Visit> ended;
    int parked_id = 1, last_id = 1;
    for (int i = 0; i * .04 <= 60; ++i) {
        const double t = i * .04, in = std::fmod(t, 3.);
        const int round = static_cast<int>(t / 3);
        const float x = static_cast<float>(in * 1000);       // one car every 3 s, seen for 2 s
        const bool passing = round > 0 && in < 2, hidden = passing && x > 850 && x < 1150;
        std::vector<Tracked> boxes;
        if (passing) {
            if (in < .02) ++last_id;
            boxes.push_back(car(x < 850 ? last_id : parked_id, x, 110, 210));
        }
        if (!hidden) boxes.push_back(car(passing && x >= 1150 ? last_id + 100 : parked_id, 1000));
        if (round > 0 && in >= 2 && in < 2.04) parked_id = last_id + 100;
        b.add_boxes(s(t), boxes);
        b.at(s(t));
        for (auto& v : b.take_ended(s(t))) ended.push_back(v);
    }
    for (auto& v : b.close_all()) ended.push_back(v);
    int passed = 0, left = 0;
    for (const auto& v : ended) {
        passed += v.moved && !v.at_parked_spot;
        left += v.moved && v.at_parked_spot;
        if (v.moved) EXPECT_GT(v.last.x - v.first.x, 1800);   // all the way, in one visit
    }
    EXPECT_EQ(passed, 19);
    EXPECT_EQ(left, 0);
}

namespace {
// Drives away to the left behind a pole: hidden from `gone` to `back` seconds in.
Tracked away(int id, double t) {
    const float w = static_cast<float>(300 - 60 * t), x = static_cast<float>(2000 - 600 * t + 60 * t * t);
    return car(id, x, 100, w, w * .6f);
}
}  // namespace

TEST(VisitBook, CarHiddenByAPoleIsOneVisit) {
    VisitBook b;
    drive(b, 0, 1.2, [](double t) { return away(1, t); });
    drive(b, 2.4, 4, [](double t) { return away(2, t); });
    const auto ended = b.take_ended(s(8));
    ASSERT_EQ(ended.size(), 1u);
    EXPECT_EQ(ended[0].first_pts, 0u);
    EXPECT_EQ(ended[0].last_pts, s(4));
    EXPECT_FLOAT_EQ(ended[0].first.x, 2000);
    const auto joined = b.take_joined();
    ASSERT_EQ(joined.size(), 1u);
    EXPECT_EQ(joined[0].second, ended[0].id);
}

// A thin pole: the front shows on one side while the back is still on the other.
TEST(VisitBook, CarSeenOnBothSidesOfAPoleIsOneVisit) {
    VisitBook b;
    for (int i = 0; i <= 100; ++i) {
        const double t = i * .04;
        std::vector<Tracked> boxes;
        const Box whole = away(1, t).box;
        const float pole_l = 900, pole_r = 1000, end = whole.x + whole.w;
        if (end > pole_r + 40) boxes.push_back(car(1, std::max(whole.x, pole_r), 100, end - std::max(whole.x, pole_r), whole.h));
        if (whole.x < pole_l - 40) boxes.push_back(car(2, whole.x, 100, std::min(end, pole_l) - whole.x, whole.h));
        b.add_boxes(s(t), boxes);
        b.at(s(t));
    }
    EXPECT_EQ(b.take_ended(s(8)).size(), 1u);
}

TEST(VisitBook, CarsFollowingBehindAPoleStayApart) {
    VisitBook b;
    for (int i = 0; i <= 150; ++i) {
        const double t = i * .04;
        std::vector<Tracked> boxes;
        for (int k = 0; k < 3; ++k) {
            const double at = t - k * 1.;
            if (at >= 0 && at <= 2) boxes.push_back(away(1 + k, at));
            if (at >= 2.4 && at <= 4) boxes.push_back(away(11 + k, at));
        }
        b.add_boxes(s(t), boxes);
        b.at(s(t));
    }
    const auto ended = b.take_ended(s(12));
    ASSERT_EQ(ended.size(), 3u);
    for (const auto& v : ended) {
        EXPECT_FLOAT_EQ(v.first.x, 2000);
        EXPECT_NEAR(static_cast<double>(v.last_pts - v.first_pts), 4e6, 1e5);
    }
}

// Two are behind a wide thing at once: they come out in the order they went in.
TEST(VisitBook, CarsComeOutFromBehindAPoleInOrder) {
    VisitBook b;
    for (int i = 0; i <= 150; ++i) {
        const double t = i * .04;
        std::vector<Tracked> boxes;
        for (int k = 0; k < 3; ++k) {
            const double at = t - k * .6;
            if (at >= 0 && at <= 1.2) boxes.push_back(away(1 + k, at));
            if (at >= 2.4 && at <= 4) boxes.push_back(away(11 + k, at));
        }
        b.add_boxes(s(t), boxes);
        b.at(s(t));
    }
    const auto ended = b.take_ended(s(12));
    ASSERT_EQ(ended.size(), 3u);
    for (const auto& v : ended) EXPECT_NEAR(static_cast<double>(v.last_pts - v.first_pts), 4e6, 1e5);
}

// In a queue: it creeps, stops, and traffic or a tree hides it before it goes on.
TEST(VisitBook, CreepingOrStoppedCarHiddenForAMomentIsOneVisit) {
    for (const bool stops : {false, true}) {
        VisitBook b;
        const auto x = [&](double t) { return static_cast<float>(stops ? 700 + 300 * std::min(t, 1.) : 970 + 12 * t); };
        drive(b, 0, 2.5, [&](double t) { return car(1, x(t)); });
        drive(b, 4, 6, [](double t) { return car(2, static_cast<float>(1350 + (t - 4) * 300)); });
        const auto ended = b.take_ended(s(10));
        ASSERT_EQ(ended.size(), 1u);
        EXPECT_EQ(ended[0].first_pts, 0u);
    }
}

// Something else standing where nobody saw it move is not the start of it.
TEST(VisitBook, StandingCarIsNotTheFirstHalfOfAPassingOne) {
    VisitBook b;
    drive(b, 0, 2.5, [](double) { return car(1, 1000); });
    drive(b, 4, 6, [](double t) { return car(2, static_cast<float>(1350 + (t - 4) * 300)); });
    EXPECT_EQ(b.take_ended(s(10)).size(), 2u);
}

TEST(VisitBook, CarComingTheOtherWayFromBehindAPoleIsAnotherCar) {
    VisitBook b;
    drive(b, 0, 1.2, [](double t) { return away(1, t); });
    drive(b, 2.4, 4, [](double t) { return car(2, static_cast<float>(800 + (t - 2.4) * 500), 100, 180, 108); });
    EXPECT_EQ(b.take_ended(s(8)).size(), 2u);
}

// The tracker gives no number until it has seen a car a few times.
TEST(VisitBook, BoxWithoutANumberOnlyContinuesAVisit) {
    VisitBook b;
    b.add_boxes(s(0), {car(0, 100)});
    EXPECT_TRUE(b.at(s(0)).empty());
    drive(b, .04, .4, [](double) { return car(3, 100); });
    b.add_boxes(s(.44), {car(0, 101)});
    EXPECT_EQ(b.at(s(.44)).size(), 1u);
}

TEST(VisitBook, Directions) {
    const auto dir = [](Box a, Box z) {
        Visit v;
        v.first = a;
        v.last = z;
        return direction(v);
    };
    EXPECT_EQ(dir({500, 0, 200, 100}, {100, 0, 200, 100}), "left");
    EXPECT_EQ(dir({100, 0, 200, 100}, {500, 0, 200, 100}), "right");
    EXPECT_EQ(dir({100, 0, 200, 100}, {100, 0, 400, 200}), "towards");
    EXPECT_EQ(dir({100, 0, 400, 200}, {100, 0, 200, 100}), "away");
    EXPECT_EQ(dir({100, 0, 200, 100}, {110, 0, 200, 100}), "still");
}

// A file cut from a longer one, or a camera, can start a little before zero.
TEST(VisitBook, TimesBeforeZeroDoNoHarm) {
    VisitBook b;
    for (int i = -20; i < 40; ++i) {
        const auto pts = static_cast<uint64_t>(static_cast<int64_t>(i) * 40000);
        b.add_boxes(pts, {car(7, static_cast<float>(400 + i * 12))});
        ASSERT_EQ(b.at(pts).size(), 1u) << i;
        b.take_ended(pts);
    }
    const auto ended = b.take_ended(s(6));
    ASSERT_EQ(ended.size(), 1u);
    EXPECT_TRUE(ended[0].moved);
}

TEST(VisitBook, CloseAll) {
    VisitBook b;
    b.add_boxes(s(1), {car(7, 0), car(8, 500)});
    EXPECT_EQ(b.close_all().size(), 2u);
    EXPECT_TRUE(b.close_all().empty());
}
