#include "pts_timeline.hpp"
#include <gtest/gtest.h>

using zm::capture::PtsTimeline;
constexpr auto V = PtsTimeline::Video;
constexpr auto A = PtsTimeline::Audio;
constexpr int64_t kSec = 1000000;

TEST(PtsTimeline, FirstConnectionPassesThrough) {
    PtsTimeline t;
    EXPECT_EQ(t.map(V, 5 * kSec, 0), 5 * kSec);
    EXPECT_EQ(t.map(A, 5 * kSec + 7, 10), 5 * kSec + 7);
    EXPECT_EQ(t.map(V, 5 * kSec + 80000, 80000), 5 * kSec + 80000);
    EXPECT_EQ(t.map(V, 5 * kSec + 40000, 90000), 5 * kSec + 40000);   // B-frame
}

TEST(PtsTimeline, ReconnectContinuesByElapsedTime) {
    PtsTimeline t;
    t.map(V, 100 * kSec, 0);
    t.on_reconnect(30 * kSec);
    EXPECT_EQ(t.map(V, 0, 30 * kSec), 130 * kSec);
    EXPECT_EQ(t.map(V, 40000, 30 * kSec + 1000), 130 * kSec + 40000);
}

TEST(PtsTimeline, AudioAndVideoStayInStepAcrossAReconnect) {
    PtsTimeline t;
    t.map(V, 100 * kSec, 0);
    t.map(A, 100 * kSec, 0);
    t.on_reconnect(5 * kSec);
    const int64_t a = t.map(A, 7 * kSec, 5 * kSec);
    const int64_t v = t.map(V, 7 * kSec + 20000, 5 * kSec + 300000);  // arrived late
    EXPECT_EQ(v - a, 20000);
}

// FFmpeg reads a few seconds of video to learn the format, then hands it over all
// at once. That video starts when the camera did, not when it was handed over.
TEST(PtsTimeline, VideoReadWhileConnectingIsNotPutInTheFuture) {
    PtsTimeline t;
    t.map(V, 100 * kSec, 0);
    t.on_reconnect(30 * kSec);
    EXPECT_EQ(t.map(V, 0, 33 * kSec), 130 * kSec);
    EXPECT_EQ(t.map(V, 3 * kSec, 33 * kSec), 133 * kSec);
    EXPECT_EQ(t.map(V, 3 * kSec + 40000, 33 * kSec + 40000), 133 * kSec + 40000);
    t.on_reconnect(40 * kSec);
    EXPECT_EQ(t.map_missing(V, 43 * kSec), 140 * kSec);
}

TEST(PtsTimeline, ClockSetWhileStreamingDoesNotMoveTime) {
    PtsTimeline t;
    t.map(V, 100 * kSec, 0);
    EXPECT_EQ(t.map(V, 5000 * kSec, 40000), 100 * kSec + 40000);
    EXPECT_EQ(t.map(V, 5000 * kSec + 40000, 80000), 100 * kSec + 80000);
    EXPECT_EQ(t.map(V, 3 * kSec, 120000), 100 * kSec + 120000);
}

TEST(PtsTimeline, StalledCameraKeepsItsOwnGap) {
    PtsTimeline t;
    t.map(V, 0, 0);
    EXPECT_EQ(t.map(V, 60 * kSec, 60 * kSec), 60 * kSec);
}

TEST(PtsTimeline, MissingTimestampUsesElapsedTime) {
    PtsTimeline t;
    EXPECT_EQ(t.map_missing(V, 500 * kSec), 0);
    t.map(V, 100 * kSec, 500 * kSec + 40000);
    const int64_t before = t.map(V, 100 * kSec + 40000, 500 * kSec + 80000);
    EXPECT_EQ(t.map_missing(V, 500 * kSec + 120000), before + 40000);
}

// The estimate must not run ahead of a camera that then carries on where it was.
TEST(PtsTimeline, MissingTimestampAfterAStallDoesNotRunAhead) {
    PtsTimeline t;
    t.map(V, 100 * kSec, 0);
    const int64_t guess = t.map_missing(V, 4 * kSec);
    EXPECT_GT(guess, 100 * kSec);
    EXPECT_LE(guess, 100 * kSec + 100000);
    EXPECT_EQ(t.map(V, 100 * kSec + 80000, 7 * kSec), 100 * kSec + 80000);
}
