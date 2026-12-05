#include "zm/AlarmState.hpp"

#include <gtest/gtest.h>

using zm::AlarmLevel;
using zm::AlarmState;

namespace {
AlarmState make() { return AlarmState(AlarmState::Config{2000, 10000}); }
}  // namespace

TEST(AlarmState, IdsMatchZoneMinder) {
    EXPECT_EQ(static_cast<uint32_t>(AlarmLevel::Idle), 1u);
    EXPECT_EQ(static_cast<uint32_t>(AlarmLevel::Alarm), 3u);
    EXPECT_EQ(static_cast<uint32_t>(AlarmLevel::Alert), 4u);
    EXPECT_STREQ(zm::alarm_level_name(AlarmLevel::Alarm), "ALARM");
}

TEST(AlarmState, ActivityRaisesAlarmThenAlertThenIdle) {
    AlarmState s = make();
    auto t = s.activity(1000, "detection", 80);
    ASSERT_TRUE(t);
    EXPECT_EQ(t->from, AlarmLevel::Idle);
    EXPECT_EQ(t->to, AlarmLevel::Alarm);
    EXPECT_EQ(t->cause, "detection");
    EXPECT_EQ(t->score, 80);
    EXPECT_FALSE(t->forced);

    EXPECT_FALSE(s.activity(2000, "detection", 60));   // already in alarm
    EXPECT_EQ(s.score(), 80);                          // keeps the highest score
    EXPECT_FALSE(s.tick(3999));                        // 1999 ms since the last trigger

    t = s.tick(4000);
    ASSERT_TRUE(t);
    EXPECT_EQ(t->to, AlarmLevel::Alert);
    EXPECT_FALSE(s.tick(13999));
    t = s.tick(14000);
    ASSERT_TRUE(t);
    EXPECT_EQ(t->from, AlarmLevel::Alert);
    EXPECT_EQ(t->to, AlarmLevel::Idle);
}

TEST(AlarmState, ActivityDuringAlertReturnsToAlarm) {
    AlarmState s = make();
    s.activity(0, "motion", 10);
    s.tick(2000);
    ASSERT_EQ(s.level(), AlarmLevel::Alert);
    auto t = s.activity(5000, "motion", 20);
    ASSERT_TRUE(t);
    EXPECT_EQ(t->from, AlarmLevel::Alert);
    EXPECT_EQ(t->to, AlarmLevel::Alarm);
}

TEST(AlarmState, ForcedOnHoldsAlarmUntilCancel) {
    AlarmState s = make();
    auto t = s.force_on(0, "Forced Web", 255);
    ASSERT_TRUE(t);
    EXPECT_EQ(t->to, AlarmLevel::Alarm);
    EXPECT_TRUE(t->forced);
    EXPECT_EQ(t->cause, "Forced Web");
    EXPECT_FALSE(s.tick(60000));                       // no timeout while forced
    EXPECT_EQ(s.level(), AlarmLevel::Alarm);

    t = s.cancel(60000);
    ASSERT_TRUE(t);
    EXPECT_EQ(t->to, AlarmLevel::Alert);               // winds down like any alarm
    t = s.tick(70000);
    ASSERT_TRUE(t);
    EXPECT_EQ(t->to, AlarmLevel::Idle);
}

TEST(AlarmState, ForcedOnDuringAlarmTakesOverTheCause) {
    AlarmState s = make();
    s.activity(0, "detection", 50);
    EXPECT_FALSE(s.force_on(100, "doorbell", 100));    // no new transition
    EXPECT_EQ(s.cause(), "doorbell");
    EXPECT_FALSE(s.tick(60000));
}

TEST(AlarmState, ForcedOffSuppressesActivity) {
    AlarmState s = make();
    s.activity(0, "detection", 50);
    auto t = s.force_off("maintenance");
    ASSERT_TRUE(t);
    EXPECT_EQ(t->to, AlarmLevel::Idle);
    EXPECT_TRUE(t->forced);
    EXPECT_FALSE(s.activity(100, "detection", 90));
    EXPECT_EQ(s.level(), AlarmLevel::Idle);

    EXPECT_FALSE(s.cancel(200));                       // nothing to wind down
    EXPECT_TRUE(s.activity(300, "detection", 90));     // follows the plugins again
}

TEST(AlarmState, ForcedOffWhenIdleChangesNothingVisible) {
    AlarmState s = make();
    EXPECT_FALSE(s.force_off(""));
    EXPECT_EQ(s.force(), AlarmState::Force::Off);
}
