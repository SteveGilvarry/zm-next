#include "stream_choice.hpp"

#include <gtest/gtest.h>

using zm::StreamChoice;
constexpr int64_t kSec = 1000000;

TEST(StreamChoice, PicksBySizeOnceEveryStreamIsKnown) {
    StreamChoice small(StreamChoice::Prefer::Smallest), large(StreamChoice::Prefer::Largest);
    for (auto* c : {&small, &large}) {
        c->announced(0, 3840, 2160, 2, 0);
        EXPECT_EQ(c->for_frame(0, 1000), -1) << "the other stream may suit better";
        c->announced(1, 640, 360, 2, kSec);
    }
    EXPECT_EQ(small.for_frame(0, kSec), 1);
    EXPECT_EQ(large.for_frame(1, kSec), 0);
}

TEST(StreamChoice, OneStreamNeedsNoWait) {
    StreamChoice c(StreamChoice::Prefer::Smallest);
    c.announced(4, 1920, 1080, 1, 0);
    EXPECT_EQ(c.for_frame(4, 0), 4);
}

TEST(StreamChoice, StopsWaitingForAStreamThatNeverComes) {
    StreamChoice c(StreamChoice::Prefer::Largest);
    c.announced(1, 640, 360, 2, 0);
    EXPECT_EQ(c.for_frame(1, StreamChoice::kWaitUs - 1), -1);
    EXPECT_EQ(c.for_frame(1, StreamChoice::kWaitUs), 1);
    // It comes after all, and suits better.
    c.announced(0, 3840, 2160, 2, 60 * kSec);
    EXPECT_EQ(c.for_frame(1, 60 * kSec), 0);
}

TEST(StreamChoice, AReconnectChangesNothing) {
    StreamChoice c(StreamChoice::Prefer::Smallest);
    c.announced(0, 1920, 1080, 2, 0);
    c.announced(1, 1920, 1080, 2, 0);
    EXPECT_EQ(c.for_frame(1, 0), 0) << "the same size: the lowest id";
    c.announced(1, 1920, 1080, 2, kSec);
    EXPECT_EQ(c.for_frame(1, kSec), 0);
}

TEST(StreamChoice, TheConfiguredStreamAlwaysWins) {
    StreamChoice c(StreamChoice::Prefer::Smallest);
    c.set(0);
    c.announced(0, 3840, 2160, 2, 0);
    c.announced(1, 640, 360, 2, 0);
    EXPECT_EQ(c.for_frame(1, 0), 0);
}

// An encoder announces its own output without a stream count. It is no camera
// stream, and may never reach the node that is choosing.
TEST(StreamChoice, IgnoresStreamsThatAreNotTheCaptures) {
    StreamChoice c(StreamChoice::Prefer::Smallest);
    c.announced(100, 320, 180, 0, 0);
    EXPECT_EQ(c.for_frame(7, 0), 7) << "nothing to compare: the first stream seen";
    c.announced(100, 320, 180, 0, 0);
    EXPECT_EQ(c.for_frame(7, 0), 7);
}
