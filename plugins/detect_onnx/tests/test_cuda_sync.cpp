// The model must see the frame it was asked about, not whatever the input buffer
// held before. Preprocessing runs on CUDA's default stream and ONNX Runtime runs
// the model on a stream of its own, so nothing orders the two unless we do.
//
// That race is timing dependent, so each test forces it: stallGpu() parks the
// default stream before the call, which holds back the preprocessing. Code that
// does not wait for it then runs the model on the previous frame every time.
#include <gtest/gtest.h>

#include "detect_cuda.hpp"
#include "detect_engine.hpp"

#include <cuda_runtime.h>
#include <onnxruntime_cxx_api.h>

#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace zm::detect;

namespace {

constexpr int kNet = 64;                       // surface size = model size: no letterbox
const char* kModel = TEST_DATA_DIR "/mean_box.onnx";  // confidence = mean input brightness

void stallGpu() {
    ASSERT_EQ(cudaLaunchHostFunc(nullptr, [](void*) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }, nullptr), cudaSuccess);
}

// A flat grey NV12 surface in device memory. brightness() is what mean_box.onnx
// reports for it (BT.601 limited range, as the preprocessing kernel converts).
struct GreySurface {
    uint8_t* mem = nullptr;
    int luma;
    explicit GreySurface(int y) : luma(y) {
        std::vector<uint8_t> px(kNet * kNet * 3 / 2, 128);
        std::memset(px.data(), y, kNet * kNet);
        if (cudaMalloc(&mem, px.size()) == cudaSuccess)
            cudaMemcpy(mem, px.data(), px.size(), cudaMemcpyHostToDevice);
        cudaDeviceSynchronize();
    }
    ~GreySurface() { cudaFree(mem); }
    uint64_t y() const { return reinterpret_cast<uint64_t>(mem); }
    uint64_t uv() const { return y() + kNet * kNet; }
    float brightness() const { return 1.164f * (luma - 16) / 255.0f; }
};

class CudaSync : public ::testing::Test {
protected:
    void SetUp() override {
        int n = 0;
        if (cudaGetDeviceCount(&n) != cudaSuccess || n == 0) GTEST_SKIP() << "no CUDA device";
        dark = std::make_unique<GreySurface>(50);
        bright = std::make_unique<GreySurface>(200);
    }
    std::unique_ptr<GreySurface> dark, bright;
};

struct Session {
    Ort::Env env{ORT_LOGGING_LEVEL_ERROR, "test"};
    std::unique_ptr<Ort::Session> s;
    Session() {
        Ort::SessionOptions so;
        OrtCUDAProviderOptions o{};
        apply_cuda_provider_tuning(o);
        so.AppendExecutionProvider_CUDA(o);
        s = std::make_unique<Ort::Session>(env, kModel, so);
    }
};

}  // namespace

TEST_F(CudaSync, SingleFrameInferenceSeesTheCurrentFrame) {
    Session m;
    auto detect = [&](const GreySurface& f) {
        return cuda_infer_nv12(*m.s, "images", "output0", f.y(), kNet, f.uv(), kNet,
                               kNet, kNet, kNet, 0.0f, {});
    };
    detect(*bright);
    for (int i = 0; i < 4; ++i) {
        const GreySurface& f = i % 2 ? *bright : *dark;
        stallGpu();
        const auto boxes = detect(f);
        ASSERT_EQ(boxes.size(), 1u);
        EXPECT_NEAR(boxes[0].confidence, f.brightness(), 0.01f) << "frame " << i;
    }
}

TEST_F(CudaSync, BatchedRegionInferenceSeesTheCurrentFrame) {
    Session m;
    std::vector<MotionRoi> regions(2);
    for (auto& r : regions) { r.active = true; r.w = r.h = kNet; }
    auto detect = [&](const GreySurface& f) {
        return cuda_infer_nv12_batch(*m.s, "images", "output0", f.y(), kNet, f.uv(), kNet,
                                     kNet, kNet, regions, kNet, 0.0f, {});
    };
    detect(*bright);
    for (int i = 0; i < 4; ++i) {
        const GreySurface& f = i % 2 ? *bright : *dark;
        stallGpu();
        const auto boxes = detect(f);
        ASSERT_EQ(boxes.size(), 2u);
        for (const auto& b : boxes) EXPECT_NEAR(b.confidence, f.brightness(), 0.01f) << "frame " << i;
    }
}

TEST_F(CudaSync, SharedEngineSeesTheCurrentFrame) {
    InferenceEngine engine(kModel, kNet, /*maxBatch=*/4, /*maxWaitUs=*/0);
    auto detect = [&](const GreySurface& f) {
        Letterbox lb;
        const float* d = cuda_preprocess_nv12(f.y(), kNet, f.uv(), kNet, kNet, kNet, kNet, lb);
        return engine.infer(d, lb, 0.0f, {});
    };
    detect(*bright);
    for (int i = 0; i < 4; ++i) {
        const GreySurface& f = i % 2 ? *bright : *dark;
        stallGpu();
        const auto boxes = detect(f);
        ASSERT_EQ(boxes.size(), 1u);
        EXPECT_NEAR(boxes[0].confidence, f.brightness(), 0.01f) << "frame " << i;
    }
}
