// test_detect_run.cpp - what the fused detector relies on around a backend:
// boxes in full-picture pixels, surfaces always returned, and a lost GPU noticed.
#include "detect_run.hpp"

#include <gtest/gtest.h>
#include <stdexcept>

using namespace zm::hw;

namespace {
// Finds one 10x10 object at the top left of whatever it is shown. Like CUDA, it
// crops from an even position.
struct FakeBackend : HwBackend {
    int held = 0;
    bool blind = false;
    const char* name() const override { return "fake"; }
    bool load_model(const zm::detect::ModelRef&) override { return true; }
    Surface acquire(uint64_t) override { ++held; Surface s; s.owner = this; s.width = 640; s.height = 480; return s; }
    void release(Surface& s) override { if (s.owner) --held; s.owner = nullptr; }
    std::vector<Region> motion(const Surface&) override { return {}; }
    DeviceTensor preprocess(const Surface&, Region crop) override {
        DeviceTensor t;
        if (blind) return t;
        t.ptr = this;
        t.org_x = crop.x & ~1;
        t.org_y = crop.y & ~1;
        return t;
    }
    std::vector<Detection> infer(const DeviceTensor&, float, const std::vector<int>&) override {
        Detection d{};
        d.w = d.h = 10;
        return {d};
    }
};
}  // namespace

TEST(DetectRun, BoxesFromARegionAreInFullPicturePixels) {
    FakeBackend be;
    Surface s = be.acquire(0);
    const auto whole = detect(be, s, {}, 0.25f, {});
    const auto part = detect(be, s, {101, 200, 64, 64}, 0.25f, {});
    ASSERT_EQ(whole.size(), 1u);
    ASSERT_EQ(part.size(), 1u);
    EXPECT_EQ(whole[0].x, 0);
    EXPECT_EQ(part[0].x, 100);
    EXPECT_EQ(part[0].y, 200);
    EXPECT_EQ(part[0].w, 10);
}

TEST(DetectRun, SurfaceIsReturnedWhenDetectionThrows) {
    FakeBackend be;
    try {
        HeldSurface s(be, 0);
        EXPECT_EQ(be.held, 1);
        throw std::runtime_error("inference failed");
    } catch (const std::exception&) {}
    EXPECT_EQ(be.held, 0);
}

TEST(DetectRun, FailedPreprocessIsAnErrorNotAnEmptyPicture) {
    FakeBackend be;
    be.blind = true;
    Surface s = be.acquire(0);
    EXPECT_THROW(detect(be, s, {}, 0.25f, {}), std::runtime_error);
}

TEST(FaultPolicy, LostGpuAsksForARestart) {
    FaultPolicy f;
    f.worked();
    for (int i = 1; i < FaultPolicy::kInARow; ++i) EXPECT_EQ(f.failed(), FaultPolicy::Action::None);
    EXPECT_EQ(f.failed(), FaultPolicy::Action::Restart);
}

// Restarting wouldn't help and would cut the recording over and over.
TEST(FaultPolicy, DetectionThatNeverWorkedIsReportedOnce) {
    FaultPolicy f;
    int reports = 0;
    for (int i = 0; i < 100; ++i) {
        const auto a = f.failed();
        EXPECT_NE(a, FaultPolicy::Action::Restart);
        reports += a == FaultPolicy::Action::Report;
    }
    EXPECT_EQ(reports, 1);
    EXPECT_TRUE(f.worked());    // recovered: say so
    EXPECT_FALSE(f.worked());
}

TEST(FaultPolicy, AnOddFailureIsForgotten) {
    FaultPolicy f;
    for (int i = 0; i < 50; ++i) {
        f.worked();
        EXPECT_EQ(f.failed(), FaultPolicy::Action::None);
    }
}
