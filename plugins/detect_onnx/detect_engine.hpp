#pragma once
// Shared, batched inference engine: ONE ORT session + ONE CUDA context serving
// many concurrent producers (camera/stream threads). Instead of each thread/
// camera owning its own session (~1 GB RAM + ~0.7 GB VRAM each) and running tiny
// one-frame inferences (full per-Run host overhead each), threads submit their
// already-preprocessed GPU tensor and a dispatcher coalesces concurrent requests
// into a single batched Run. Fixes the two costs we measured: memory (one context)
// and CPU (per-Run overhead amortised over the batch). Requires a dynamic-batch
// model. Compiled only when ZM_WITH_CUDA is enabled.

#ifdef ZMP_WITH_CUDA

#include "detect_model.hpp"              // Box, Letterbox, DetectModel
#include <onnxruntime_cxx_api.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

namespace zm::detect {

// CUDA execution provider options for every ORT session we create (the shared
// engine and detect_onnx's own). ORT's defaults suit one long-lived model, not a
// session per camera:
//   * cudnn_conv_algo_search defaults to EXHAUSTIVE, which benchmarks conv
//     algorithms and reserves large workspaces the first time it sees each input
//     shape: host RSS climbs for minutes after start.
//   * arena_extend_strategy defaults to kNextPowerOfTwo, which doubles the arena
//     and overshoots what is used.
// So HEURISTIC search and kSameAsRequested by default, each overridable per
// process to A/B on one binary:
//   ZM_ORT_CUDNN_ALGO       = heuristic (default) | exhaustive | default
//   ZM_ORT_ARENA_STRATEGY   = requested (default) | power2
//   ZM_ORT_GPU_MEM_LIMIT_MB = <n>  (unset or 0: no limit)
inline void apply_cuda_provider_tuning(OrtCUDAProviderOptions& o) {
    const char* algo = std::getenv("ZM_ORT_CUDNN_ALGO");
    if (algo && std::string(algo) == "exhaustive")
        o.cudnn_conv_algo_search = OrtCudnnConvAlgoSearchExhaustive;
    else if (algo && std::string(algo) == "default")
        o.cudnn_conv_algo_search = OrtCudnnConvAlgoSearchDefault;
    else
        o.cudnn_conv_algo_search = OrtCudnnConvAlgoSearchHeuristic;

    const char* arena = std::getenv("ZM_ORT_ARENA_STRATEGY");
    o.arena_extend_strategy = (arena && std::string(arena) == "power2") ? 0 : 1;

    if (const char* lim = std::getenv("ZM_ORT_GPU_MEM_LIMIT_MB")) {
        const long mb = std::atol(lim);
        if (mb > 0) o.gpu_mem_limit = static_cast<size_t>(mb) * 1024 * 1024;
    }
}

class InferenceEngine {
public:
    // model: needs a dynamic batch dim when maxBatch (the cap per Run) is over 1.
    // maxWaitUs: linger after the first request to let a batch fill (latency knob).
    InferenceEngine(const ModelRef& model, int maxBatch, int maxWaitUs);
    ~InferenceEngine();

    // d_chw: device pointer to one [3,net,net] float tensor, RGB 0..1 whatever the
    // model wants (the engine converts its own copy). Caller-owned; it
    // must stay valid until this returns, which it does as the call blocks. Returns the
    // decoded boxes for that tensor. Concurrent calls are batched into one Run.
    std::vector<Box> infer(const float* d_chw, const Letterbox& lb, float conf,
                           const std::vector<int>& allow);

    // The same for a tensor in host memory (zm-infer's receive buffer): copied
    // straight into the batch, with no device staging of its own. Pinned host
    // memory makes that copy DMA, about twice as fast as pageable.
    std::vector<Box> infer_host(const float* h_chw, const Letterbox& lb, float conf,
                                const std::vector<int>& allow);

    // Process-wide singleton per ModelRef, shared across all threads/plugins.
    // Batches of changing size run far slower than single tensors (docs/Performance.md),
    // so the default is one. maxBatch/maxWaitUs apply when the engine is first created. Throws when the
    // model can't be loaded or read, needs a fixed batch size, or kMaxModels are loaded.
    static InferenceEngine& get(const ModelRef& model, int maxBatch = 1, int maxWaitUs = 0);

    const DetectModel& model() const { return model_; }

    // Each engine is a session and CUDA arena that is never freed (see get()), so
    // a process holds at most this many: real deployments use one or two.
    static constexpr size_t kMaxModels = 8;

    long runs() const { return runs_.load(); }      // number of batched Runs
    long items() const { return items_.load(); }    // total tensors processed

private:
    struct Req {
        const float* src;
        bool src_is_host = false;
        Letterbox lb;
        float conf;
        const std::vector<int>* allow;
        std::promise<std::vector<Box>> prom;
    };
    void loop();
    void warmup();  // one Run per batch size, so no live request pays a shape's first-Run cost

    Ort::Env env_;
    Ort::SessionOptions so_;
    std::unique_ptr<Ort::Session> sess_;
    DetectModel model_;
    int net_, maxBatch_, maxWaitUs_;
    size_t per_ = 0;
    void* d_batch_ = nullptr;             // [maxBatch,3,net,net] device staging

    std::queue<Req*> q_;
    std::mutex m_;
    std::condition_variable cv_;
    std::thread th_;
    bool stop_ = false;
    std::atomic<long> runs_{0}, items_{0};

    // Profiling (ZM_INFER_PROFILE_EVERY batches per stderr line, default 256, 0
    // off): the copy into the batch timed apart from Run, to judge whether that
    // copy is worth more work (zm-api docs/ZMNEXT_SHARED_INFERENCE_PLAN.md,
    // Phase 2). Members, not statics: each engine runs its own loop().
    struct Profile {
        uint64_t batches = 0, items = 0, host = 0;
        double copyMs = 0, copyMaxMs = 0, runMs = 0;
        size_t fill = 0, fillMax = 0, backlogMax = 0;
        std::array<float, 512> frac{};  // copy / (copy + Run), per batch
        size_t fracN = 0, fracI = 0;
        std::chrono::steady_clock::time_point since;
    } prof_;
    void profile(int n, size_t backlog, size_t host, std::chrono::steady_clock::time_point t0,
                 std::chrono::steady_clock::time_point t1, std::chrono::steady_clock::time_point t2);
};

}  // namespace zm::detect

#endif  // ZMP_WITH_CUDA
