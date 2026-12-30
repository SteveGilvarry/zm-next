// test_hw_backend_cpu.cpp - the CPU backend with a zm-infer stand-in.
#include "detect_run.hpp"
#include "infer_remote.hpp"

#include <gtest/gtest.h>
#include <atomic>
#include <unistd.h>

extern "C" {
#include <libavutil/frame.h>
}

using namespace zm::hw;

namespace {
AVFrame* grey_frame(int w, int h, uint8_t luma) {
    AVFrame* f = av_frame_alloc();
    f->format = AV_PIX_FMT_YUV420P;
    f->width = w;
    f->height = h;
    av_frame_get_buffer(f, 0);
    for (int p = 0; p < 3; ++p)
        std::fill(f->data[p], f->data[p] + static_cast<size_t>(f->linesize[p]) * (p ? (h + 1) / 2 : h), p ? 128 : luma);
    return f;
}
}  // namespace

TEST(CpuBackend, NeedsTheSharedDetector) {
    auto be = make_backend("cpu");
    ASSERT_NE(be, nullptr);
    EXPECT_FALSE(be->load_model({"/models/yolo.onnx", 64, ""}));
    EXPECT_NE(be->load_error().find("infer_endpoint"), std::string::npos) << be->load_error();
}

TEST(CpuBackend, DetectsInARegionThroughTheSharedDetector) {
    const std::string sock = "/tmp/zm_cpu_backend_" + std::to_string(::getpid()) + ".sock";
    std::atomic<int> calls{0};
    zm::infer::InferServer srv({sock, {}, "test", 0, nullptr},
        [](const zm::detect::ModelRef&, std::string&) { return true; },
        [&](const zm::detect::ModelRef& model, const float* chw, const zm::detect::Letterbox& lb, float conf, const std::vector<int>&) {
            ++calls;
            EXPECT_NEAR(chw[static_cast<size_t>(model.net) * model.net / 2 + model.net / 2], 1.0f, 0.01f);
            zm::detect::Box b;
            b.w = static_cast<float>(lb.src_w);
            b.h = static_cast<float>(lb.src_h);
            b.confidence = conf;
            b.class_id = 2;
            return std::vector<zm::detect::Box>{b};
        });
    std::string err;
    ASSERT_TRUE(srv.start(err)) << err;
    auto be = make_backend("cpu");
    ASSERT_NE(be, nullptr);
    ASSERT_TRUE(be->set_option("infer_endpoint", sock));
    ASSERT_TRUE(be->load_model({"/models/yolo.onnx", 64, ""}));

    AVFrame* f = grey_frame(640, 360, 235);
    HeldSurface held(*be, reinterpret_cast<uint64_t>(f));
    av_frame_free(&f);   // the decoder is done with it; the held one stays readable
    ASSERT_TRUE(static_cast<bool>(held));
    EXPECT_EQ(held.get().width, 640);
    EXPECT_TRUE(be->motion(held.get()).empty());
    const auto boxes = detect(*be, held.get(), {100, 50, 200, 120}, 0.5f, {});
    ASSERT_EQ(boxes.size(), 1u);
    EXPECT_EQ(boxes[0].x, 100);
    EXPECT_EQ(boxes[0].y, 50);
    EXPECT_EQ(boxes[0].w, 200);
    EXPECT_EQ(boxes[0].h, 120);
    EXPECT_EQ(calls, 1);
    srv.stop();
}

TEST(CpuBackend, GateSeesWhatChanged) {
    auto be = make_backend("cpu");
    ASSERT_NE(be, nullptr);
    AVFrame* dark = grey_frame(640, 360, 50);
    AVFrame* light = grey_frame(640, 360, 150);
    HeldSurface a(*be, reinterpret_cast<uint64_t>(dark)), b(*be, reinterpret_cast<uint64_t>(light));
    EXPECT_TRUE(be->motion(a.get()).empty());
    EXPECT_EQ(be->motion(b.get()).size(), 1u);
    MotionStats st;
    ASSERT_TRUE(be->motion_stats(st));
    EXPECT_EQ(st.changed, st.cells);
    av_frame_free(&dark);
    av_frame_free(&light);
}
