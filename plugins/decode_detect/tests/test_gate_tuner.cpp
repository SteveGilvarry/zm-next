#include "gate_tuner.hpp"

#include <gtest/gtest.h>

using zm::gate::Box;
using zm::gate::Config;
using zm::gate::Tuner;

namespace {
Box car(float x) { return {2, 0.9f, x, 100, 200, 100}; }
Config teaching() { Config c; c.teach = true; c.persist_frames = 3; return c; }
}  // namespace

TEST(GateTunerTest, EveryFiringFrameCountsByDefault) {
    Tuner t;
    EXPECT_TRUE(t.accept(true));
    EXPECT_FALSE(t.accept(false));
    EXPECT_TRUE(t.accept(true));
    EXPECT_EQ(t.held(), 0u);
}

TEST(GateTunerTest, LoneFiringFramesAreHeld) {
    Config c; c.persist_frames = 3;
    Tuner t(c);
    EXPECT_FALSE(t.accept(true));    // a keyframe pulse: one frame, sometimes two
    EXPECT_FALSE(t.accept(true));
    EXPECT_FALSE(t.accept(false));
    EXPECT_FALSE(t.accept(true));
    EXPECT_FALSE(t.accept(true));
    EXPECT_TRUE(t.accept(true));     // third in a row
    EXPECT_TRUE(t.accept(true));     // and it keeps counting while the run lasts
    EXPECT_EQ(t.held(), 4u);
}

TEST(GateTunerTest, TeachingOffNeverProbesOrScales) {
    Tuner t;
    EXPECT_FALSE(t.probe_due(100));
    EXPECT_FALSE(t.fired(100, {car(0)}).has_value());
    EXPECT_DOUBLE_EQ(t.scale(), 1.0);
}

TEST(GateTunerTest, FiringOnAStillSceneRaisesTheBar) {
    Tuner t(teaching());
    double time = 0;
    std::optional<double> changed;
    for (int i = 0; i < 80 && !changed; ++i, time += 0.04) changed = t.fired(time, {car(500)});
    ASSERT_TRUE(changed.has_value());
    EXPECT_DOUBLE_EQ(*changed, 1.25);
}

TEST(GateTunerTest, FiringOnMovingObjectsLeavesTheBarAlone) {
    Tuner t(teaching());
    double time = 0;
    for (int i = 0; i < 300; ++i, time += 0.04)
        EXPECT_FALSE(t.fired(time, {car(10.0f * i)}).has_value());   // 250 px a second
    EXPECT_DOUBLE_EQ(t.scale(), 1.0);
}

TEST(GateTunerTest, LowConfidenceDetectionsDoNotCountAsMovement) {
    Tuner t(teaching());
    double time = 0;
    std::optional<double> changed;
    for (int i = 0; i < 80 && !changed; ++i, time += 0.04) {
        Box b = car(10.0f * i);
        b.confidence = 0.3f;
        changed = t.fired(time, {b});
    }
    EXPECT_TRUE(changed.has_value());
}

TEST(GateTunerTest, ProbeThatFindsAnArrivalLowersTheBar) {
    Tuner t(teaching());
    ASSERT_TRUE(t.probe_due(10));
    auto first = t.probe(10, {car(500)});          // nothing to compare with yet
    EXPECT_FALSE(first.moved);
    EXPECT_FALSE(t.probe_due(10.2));
    ASSERT_TRUE(t.probe_due(10.6));                // looks again soon
    auto second = t.probe(10.6, {car(500)});       // the parked car again
    EXPECT_FALSE(second.moved);
    EXPECT_FALSE(t.probe_due(12));
    ASSERT_TRUE(t.probe_due(15.7));
    auto third = t.probe(15.7, {car(500), {0, 0.8f, 1500, 300, 80, 200}});   // someone walked in
    EXPECT_TRUE(third.moved);
    ASSERT_TRUE(third.scale.has_value());
    EXPECT_DOUBLE_EQ(*third.scale, 0.7);
    EXPECT_EQ(t.probes(), 3u);
}

TEST(GateTunerTest, ScaleStaysInsideItsLimits) {
    Config c = teaching();
    c.max_scale = 1.5;
    c.min_scale = 0.6;
    Tuner t(c);
    double time = 0;
    for (int i = 0; i < 600; ++i, time += 0.04) t.fired(time, {car(500)});
    EXPECT_DOUBLE_EQ(t.scale(), 1.5);
    for (int i = 0; i < 20; ++i, time += 6) {
        t.probe(time, {car(500)});
        t.probe(time + 0.5, {car(500), car(2000.0f + 300 * i)});
    }
    EXPECT_DOUBLE_EQ(t.scale(), 0.6);
}

// The same parked car has other pixels then, and has not moved.
TEST(GateTunerTest, StartsOverForAPictureOfAnotherSize) {
    Config c;
    c.teach = true;
    Tuner tuner(c);
    double t = 0;
    for (; t < 10; t += 1) tuner.probe(t, {{2, 0.9f, 400, 400, 200, 100}});
    tuner.start_over();
    const auto r = tuner.probe(t, {{2, 0.9f, 200, 200, 100, 50}});
    EXPECT_FALSE(r.moved);
    EXPECT_FALSE(r.scale);
}

TEST(GateTunerTest, ClockRestartForgetsOldInferences) {
    Tuner t(teaching());
    t.fired(1000, {car(500)});
    EXPECT_TRUE(t.probe_due(3));                   // the file looped
    EXPECT_FALSE(t.probe(3, {car(900)}).moved);    // no comparison across the restart
}
