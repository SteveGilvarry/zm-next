#include "detect_engine.hpp"

#ifdef ZMP_WITH_CUDA

#include <cuda_runtime.h>
#include <array>
#include <chrono>
#include <map>
#include <stdexcept>
#include <utility>

namespace zm::detect {

InferenceEngine::InferenceEngine(const std::string& model, int net, int maxBatch, int maxWaitUs)
    : env_(ORT_LOGGING_LEVEL_ERROR, "engine"), net_(net), maxBatch_(maxBatch), maxWaitUs_(maxWaitUs) {
    cudaSetDeviceFlags(cudaDeviceScheduleBlockingSync);   // CPU sleeps on GPU waits
    so_.SetIntraOpNumThreads(1);
    so_.SetGraphOptimizationLevel(ORT_ENABLE_ALL);
    OrtCUDAProviderOptions o{};
    apply_cuda_provider_tuning(o);
    so_.AppendExecutionProvider_CUDA(o);
    sess_ = std::make_unique<Ort::Session>(env_, model.c_str(), so_);
    Ort::AllocatorWithDefaultOptions a;
    in_ = sess_->GetInputNameAllocated(0, a).get();
    out_ = sess_->GetOutputNameAllocated(0, a).get();

    // Fail at load, where the caller (zm-infer's register, a worker's start) can
    // report it, not on the first batched Run. Requests from several cameras are
    // coalesced, so a model exported with a fixed batch size fails every Run of
    // two or more (a dim of -1 or 0 is dynamic).
    const auto inShape = sess_->GetInputTypeInfo(0).GetTensorTypeAndShapeInfo().GetShape();
    if (maxBatch_ > 1 && !inShape.empty() && inShape[0] > 0)
        throw std::runtime_error("model has a fixed batch size of " + std::to_string(inShape[0]) +
                                 "; the shared engine needs a dynamic-batch export");

    per_ = static_cast<size_t>(3) * net_ * net_;
    // cudaMalloc doesn't throw: under VRAM pressure it leaves the pointer null,
    // and the first batch copy would then crash the dispatcher.
    const cudaError_t me = cudaMalloc(&d_batch_, per_ * maxBatch_ * sizeof(float));
    if (me != cudaSuccess || !d_batch_) {
        d_batch_ = nullptr;
        throw std::runtime_error(std::string("cudaMalloc for the batch buffer failed: ") + cudaGetErrorString(me));
    }
    warmup();
    th_ = std::thread(&InferenceEngine::loop, this);
}

InferenceEngine::~InferenceEngine() {
    { std::lock_guard<std::mutex> lk(m_); stop_ = true; }
    cv_.notify_all();
    if (th_.joinable()) th_.join();
    if (d_batch_) cudaFree(d_batch_);
}

// Run every batch size once, on zeros, before serving. The first Run of each
// input shape builds that shape's kernels (cuDNN algorithm choice, and a JIT
// compile when the driver has no cached build for this GPU: seconds per shape).
// Paid lazily, those land on live requests whenever a new number of cameras
// happens to coalesce, stack past request timeouts, and look like a hung Run to
// zm-infer's watchdog. Paid here, they happen once, at load.
void InferenceEngine::warmup() {
    if (cudaMemset(d_batch_, 0, per_ * maxBatch_ * sizeof(float)) != cudaSuccess)
        throw std::runtime_error("cudaMemset for the warm-up batch failed");
    Ort::MemoryInfo cudaMem("Cuda", OrtArenaAllocator, 0, OrtMemTypeDefault);
    for (int n = 1; n <= maxBatch_; ++n) {
        const std::array<int64_t, 4> shp{n, 3, net_, net_};
        Ort::Value t = Ort::Value::CreateTensor<float>(cudaMem, static_cast<float*>(d_batch_),
                                                       per_ * n, shp.data(), shp.size());
        Ort::IoBinding b(*sess_);
        b.BindInput(in_.c_str(), t);
        b.BindOutput(out_.c_str(), Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault));
        sess_->Run(Ort::RunOptions{nullptr}, b);
    }
    const cudaError_t se = cudaDeviceSynchronize();
    if (se != cudaSuccess)
        throw std::runtime_error(std::string("warm-up failed: ") + cudaGetErrorString(se));
}

std::vector<Box> InferenceEngine::infer(const float* d_chw, const Letterbox& lb, float conf,
                                        const std::vector<int>& allow) {
    Req r; r.src = d_chw; r.lb = lb; r.conf = conf; r.allow = &allow;
    auto fut = r.prom.get_future();
    { std::lock_guard<std::mutex> lk(m_); q_.push(&r); }
    cv_.notify_one();
    return fut.get();
}

void InferenceEngine::loop() {
    while (true) {
        std::vector<Req*> batch;
        {
            std::unique_lock<std::mutex> lk(m_);
            cv_.wait(lk, [&] { return stop_ || !q_.empty(); });
            if (stop_ && q_.empty()) return;
            // Linger briefly so concurrent producers coalesce into one Run.
            if (q_.size() < static_cast<size_t>(maxBatch_) && maxWaitUs_ > 0)
                cv_.wait_for(lk, std::chrono::microseconds(maxWaitUs_),
                             [&] { return stop_ || q_.size() >= static_cast<size_t>(maxBatch_); });
            while (!q_.empty() && batch.size() < static_cast<size_t>(maxBatch_)) {
                batch.push_back(q_.front()); q_.pop();
            }
        }
        const int N = static_cast<int>(batch.size());
        if (N == 0) continue;
        // A failed Run (ORT or CUDA) must reach every caller in the batch as an
        // exception, not take the process down from this thread.
        try {

        // Assemble a contiguous [N,3,net,net] batch from each request's tensor.
        // A failed copy is a CUDA fault (they are sticky); running on would feed
        // the model stale data, so it fails the batch like a failed Run.
        for (int i = 0; i < N; ++i) {
            const cudaError_t ce = cudaMemcpy(static_cast<float*>(d_batch_) + static_cast<size_t>(i) * per_,
                                              batch[i]->src, per_ * sizeof(float), cudaMemcpyDeviceToDevice);
            if (ce != cudaSuccess)
                throw std::runtime_error(std::string("batch copy failed: ") + cudaGetErrorString(ce));
        }

        Ort::MemoryInfo cudaMem("Cuda", OrtArenaAllocator, 0, OrtMemTypeDefault);
        const std::array<int64_t, 4> shp{N, 3, net_, net_};
        Ort::Value t = Ort::Value::CreateTensor<float>(cudaMem, static_cast<float*>(d_batch_),
                                                       per_ * N, shp.data(), shp.size());
        Ort::IoBinding b(*sess_);
        b.BindInput(in_.c_str(), t);
        b.BindOutput(out_.c_str(), Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault));
        sess_->Run(Ort::RunOptions{nullptr}, b);
        const cudaError_t se = cudaDeviceSynchronize();
        if (se != cudaSuccess)
            throw std::runtime_error(std::string("cudaDeviceSynchronize failed: ") + cudaGetErrorString(se));
        runs_.fetch_add(1); items_.fetch_add(N);

        auto outs = b.GetOutputValues();
        const float* od = outs.empty() ? nullptr : outs[0].GetTensorData<float>();
        const auto shape = outs.empty() ? std::vector<int64_t>{} : outs[0].GetTensorTypeAndShapeInfo().GetShape();
        const int rows = (shape.size() == 3 && shape.back() == 6) ? static_cast<int>(shape[1]) : 0;
        for (int i = 0; i < N; ++i) {
            std::vector<Box> boxes;
            if (od && rows > 0)
                boxes = decode_nms_free(od + static_cast<size_t>(i) * rows * 6, rows,
                                        batch[i]->lb, batch[i]->conf, *batch[i]->allow);
            batch[i]->prom.set_value(std::move(boxes));
        }
        } catch (...) {
            for (auto* r : batch) {
                try { r->prom.set_exception(std::current_exception()); } catch (...) {}  // already satisfied
            }
        }
    }
}

InferenceEngine& InferenceEngine::get(const std::string& model, int net, int maxBatch, int maxWaitUs) {
    // Leaked on purpose: a process-wide singleton must NOT be destroyed at exit,
    // or its ORT/CUDA teardown races the driver shutdown (CUDA failure 4). The OS
    // reclaims everything at exit anyway.
    static std::mutex mm;
    static auto* reg = new std::map<std::pair<std::string, int>, InferenceEngine*>();  // one per (model, input size)
    std::lock_guard<std::mutex> lk(mm);
    const auto key = std::make_pair(model, net);
    if (auto it = reg->find(key); it != reg->end()) return *it->second;
    if (reg->size() >= kMaxModels)
        throw std::runtime_error("already " + std::to_string(reg->size()) + " models loaded (the limit)");
    auto* e = new InferenceEngine(model, net, maxBatch, maxWaitUs);  // throws: nothing is registered
    (*reg)[key] = e;
    return *e;
}

}  // namespace zm::detect

#endif  // ZMP_WITH_CUDA
