// Following vehicles as visits. Times are in seconds here, microseconds in the book.
#include "../visit_book.hpp"

#include <gtest/gtest.h>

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
    const auto ended = b.take_ended(s(12));
    ASSERT_EQ(ended.size(), 1u);
    EXPECT_TRUE(ended[0].moved);
    b.add_boxes(s(13), {car(9, 600)});
    EXPECT_TRUE(b.at(s(13))[0].first.at_parked_spot);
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
    const auto left = b.take_ended(s(17));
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
TEST(VisitBook, ParkedCarFoundAgainAtOnceIsStillParked) {
    VisitBook b;
    drive(b, 0, 6, [](double) { return car(7, 300); });
    b.add_boxes(s(6.3), {car(9, 302)});
    const auto v = b.at(s(6.3));
    ASSERT_EQ(v.size(), 1u);
    EXPECT_TRUE(v[0].first.at_parked_spot);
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
    const auto v = b.take_ended(s(18));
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

TEST(VisitBook, CloseAll) {
    VisitBook b;
    b.add_boxes(s(1), {car(7, 0), car(8, 500)});
    EXPECT_EQ(b.close_all().size(), 2u);
    EXPECT_TRUE(b.close_all().empty());
}
