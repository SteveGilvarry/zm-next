#include "zm/FrameRates.hpp"

#include <gtest/gtest.h>

using zm::FrameRates;

namespace {
void capture(FrameRates& r, uint32_t stream, int n) { while (n-- > 0) r.captured(stream); }
void analyse(FrameRates& r, const void* stage, int n) { while (n-- > 0) r.analysed(stage); }
}  // namespace

TEST(FrameRates, CaptureIsTheCarriedStreams) {
    FrameRates r;
    capture(r, 0, 100);
    capture(r, 1, 125);
    EXPECT_DOUBLE_EQ(r.take(5, 0).capture, 20);
}

TEST(FrameRates, CaptureIsTheFastestWhenTheCameraDoesNotSendTheCarriedStream) {
    FrameRates r;
    capture(r, 0, 100);
    capture(r, 1, 50);
    EXPECT_DOUBLE_EQ(r.take(5, 100).capture, 20);
    capture(r, 0, 25);
    EXPECT_DOUBLE_EQ(r.take(5, -1).capture, 5);
}

TEST(FrameRates, AnalysisIsTheBusiestStages) {
    FrameRates r;
    int gate = 0, detector = 0;
    analyse(r, &gate, 75);
    analyse(r, &detector, 10);
    EXPECT_DOUBLE_EQ(r.take(5, 0).analysis, 15);
}

TEST(FrameRates, EachTakeStartsAgain) {
    FrameRates r;
    capture(r, 0, 100);
    analyse(r, &r, 100);
    r.take(5, 0);
    const auto now = r.take(5, 0);
    EXPECT_DOUBLE_EQ(now.capture, 0);
    EXPECT_DOUBLE_EQ(now.analysis, 0);
}

TEST(FrameRates, NoTimePassedIsNoRate) {
    FrameRates r;
    capture(r, 0, 1);
    EXPECT_DOUBLE_EQ(r.take(0, 0).capture, 0);
}
