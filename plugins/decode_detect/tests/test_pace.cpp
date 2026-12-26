#include "../pace.hpp"

#include <gtest/gtest.h>

using zm::gate::Pace;

namespace {
int looks(Pace& pace, double from, double seconds, double fps) {
    int n = 0;
    for (int i = 0; i < static_cast<int>(seconds * fps); ++i) n += pace.due(from + i / fps);
    return n;
}
}  // namespace

TEST(Pace, NoLimitLooksAtEveryPicture) {
    Pace pace;
    EXPECT_EQ(looks(pace, 0, 10, 25), 250);
}

// 25 does not divide by 10: the average still has to come out right.
TEST(Pace, KeepsTheRateOnAverage) {
    Pace ten(10), five(5), slow(0.5);
    EXPECT_NEAR(looks(ten, 0, 20, 25), 200, 1);
    EXPECT_NEAR(looks(five, 1000, 20, 12.5), 100, 1);
    EXPECT_NEAR(looks(slow, 0, 60, 25), 30, 1);
}

TEST(Pace, ALimitAboveTheCamerasRateChangesNothing) {
    Pace pace(30);
    EXPECT_EQ(looks(pace, 0, 10, 25), 250);
    Pace same(25);
    EXPECT_GE(looks(same, 0.013, 40, 25), 995);
}

TEST(Pace, DoesNotCatchUpAfterAGap) {
    Pace pace(5);
    looks(pace, 0, 2, 25);
    EXPECT_NEAR(looks(pace, 100, 2, 25), 10, 1);
}

TEST(Pace, AClockThatRestartsGoesOn) {
    Pace pace(5);
    looks(pace, 1000, 2, 25);
    EXPECT_NEAR(looks(pace, 0, 2, 25), 10, 1);
}
