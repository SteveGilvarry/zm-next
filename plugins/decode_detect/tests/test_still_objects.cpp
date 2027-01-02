#include "../still_objects.hpp"

#include <gtest/gtest.h>

using zm::gate::Box;
using zm::gate::StillObjects;

namespace {
Box at(float x, float y, float w = 107, float h = 95) { return {2, 0.8f, x, y, w, h}; }

// Sees one box every 0.1 s; `box(s)` is where it is after s seconds. True if the
// last look found it still.
template <class F>
bool watch(StillObjects& still, double from, double seconds, F box, const std::string& kind = "car") {
    bool last = false;
    for (int i = 0; i <= static_cast<int>(seconds * 10); ++i) last = still.seen(from + i / 10.0, {box(i / 10.0)}, {kind})[0];
    return last;
}
const auto parked = [](double s) { return at(322 + static_cast<float>(static_cast<int>(s * 10) % 5) * 2, 437); };
}  // namespace

TEST(StillObjects, AParkedCarIsStillAfterAWhile) {
    StillObjects still(30);
    EXPECT_FALSE(watch(still, 0, 25, parked));
    EXPECT_TRUE(watch(still, 25.1, 10, parked));
}

// Traffic only wakes the detector for a few seconds at a time.
TEST(StillObjects, ShortSightingsOfAParkedCarAddUp) {
    StillObjects still(30);
    bool last = false;
    for (int pass = 0; pass < 20; ++pass) last = watch(still, pass * 300, 5, parked);
    EXPECT_TRUE(last);
    EXPECT_TRUE(watch(still, 20 * 300, 0, parked));   // from the first look
}

TEST(StillObjects, CarsPassingTheSameSpotAreNot) {
    StillObjects still(30);
    for (int car = 0; car < 500; ++car)
        for (int i = 0; i < 40; ++i)
            ASSERT_FALSE(still.seen(car * 10 + i / 10.0, {at(static_cast<float>(i * 15), 437)}, {"car"})[0]) << car;
}

TEST(StillObjects, SomeoneWalkingTowardsTheCameraIsNot) {
    StillObjects still(30);
    // 40 m away at 1.4 m/s, for 25 s.
    const auto walker = [](double s) {
        const float h = static_cast<float>(4000 / (40 - 1.4 * s));
        return at(600 - h / 6, 300 - h / 2, h / 3, h);
    };
    for (int i = 0; i < 250; ++i) EXPECT_FALSE(still.seen(i / 10.0, {walker(i / 10.0)}, {"person"})[0]) << i;
}

TEST(StillObjects, AParkedCarThatDrivesOffTriggersAgain) {
    StillObjects still(30);
    ASSERT_TRUE(watch(still, 0, 40, parked));
    EXPECT_FALSE(watch(still, 40.1, 1, [](double s) { return at(330 + static_cast<float>(s) * 60, 437); }));
}

// The region the detector looks at can cut through the car.
TEST(StillObjects, PartOfAParkedCarIsStill) {
    StillObjects still(30);
    ASSERT_TRUE(watch(still, 0, 40, parked));
    EXPECT_TRUE(still.seen(41, {at(326, 437, 50, 95)}, {"car"})[0]);
    EXPECT_FALSE(still.seen(41.1, {at(340, 440, 30, 80)}, {"person"})[0]);   // someone beside it
}

TEST(StillObjects, ACarAndATruckAreTheSameParkedThing) {
    StillObjects still(30);
    ASSERT_TRUE(watch(still, 0, 40, parked));
    EXPECT_TRUE(watch(still, 40.1, 0, parked, "truck"));
}

TEST(StillObjects, AClockThatRestartsStartsAgain) {
    StillObjects still(30);
    ASSERT_TRUE(watch(still, 1000, 40, parked));
    EXPECT_FALSE(watch(still, 0, 5, parked));
}

// At one look every two seconds, the time between looks is not an absence.
TEST(StillObjects, StartsOverForAPictureOfAnotherSize) {
    StillObjects still(1);
    const std::vector<Box> parked = {{2, 0.6f, 100, 100, 60, 40}};
    for (int i = 0; i < 20; ++i) still.seen(i * 0.2, parked, {"car"});
    EXPECT_TRUE(still.seen(4, parked, {"car"})[0]);
    still.start_over();
    EXPECT_FALSE(still.seen(4.2, parked, {"car"})[0]);
}

TEST(StillObjects, WorksAtALowAnalysisRate) {
    StillObjects still(30, 2);
    bool last = false;
    for (int i = 0; i < 20; ++i) last = still.seen(i * 2.0, {parked(0)}, {"car"})[0];
    EXPECT_TRUE(last);
}

TEST(StillObjects, ZeroMarksNothing) {
    StillObjects still(0);
    EXPECT_FALSE(watch(still, 0, 100, parked));
}

// Behind a motion gate that lets one picture through now and then.
TEST(StillObjects, LooksFarApartAreOneSightingWhenAskedTo) {
    for (const double gap : {0.0, 60.0}) {
        StillObjects s(30, 0, gap);
        bool still = false;
        for (int i = 0; i <= 8; ++i) still = s.seen(i * 5.0, {at(100, 100)}, {"car"})[0];
        EXPECT_EQ(still, gap > 0) << gap;
    }
}

TEST(StillObjects, WhatALookMissedWasNotThereAllTheWhile) {
    StillObjects s(30, 0, 60);
    for (int i = 0; i < 40; ++i) {   // another car in the same spot, every other look
        const std::vector<Box> boxes = i % 2 ? std::vector<Box>{} : std::vector<Box>{at(100, 100)};
        const auto still = s.seen(i * 5.0, boxes, std::vector<std::string>(boxes.size(), "car"));
        for (const bool b : still) EXPECT_FALSE(b) << i;
    }
}
