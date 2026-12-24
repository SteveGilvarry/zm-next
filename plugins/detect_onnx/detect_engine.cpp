#include "detect_engine.hpp"

#ifdef ZMP_WITH_CUDA

#include <cuda_runtime.h>
#include <array>
#include <chrono>
#include <algorithm>
#include <cstdio>
#include <map>
#include <stdexcept>
#include <utility>

namespace zm::detect {

namespace {

// stderr writer for profile lines that never blocks its caller. The caller is
// the dispatcher every camera waits on, in a daemon whose watchdog exits when
// work stops finishing, so a stderr pipe nobody drains must not stall it: lines
// go to a small queue (dropped when it is full) written by a thread of its own.
void emit_async(std::string line) {
    // Allocated once and never freed. The writer thread is detached and waits
    // on `cv` for the life of the process; as plain statics these were destroyed
    // at exit, and destroying a condition variable that still has a waiter
    // blocks forever, so a worker that had run inference never exited.
    struct State {
        std::mutex mu;
        std::condition_variable cv;
        std::queue<std::string> q;
        bool started = false;
    };
    static State& s = *new State;
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.started) {
        s.started = true;
        std::thread([] {
            for (;;) {
                std::string out;
                {
                    std::unique_lock<std::mutex> u(s.mu);
                    s.cv.wait(u, [] { return !s.q.empty(); });
                    out = std::move(s.q.front());
                    s.q.pop();
                }
                std::fputs(out.c_str(), stderr);
                std::fflush(stderr);
            }
        }).detach();
    }
    if (s.q.size() < 32) {
        s.q.push(std::move(line));
        s.cv.notify_one();
    }
}

uint64_t profile_every() {
    static const uint64_t n = [] {
        const char* e = std::getenv("ZM_INFER_PROFILE_EVERY");
        const long v = e ? std::atol(e) : 256;
        return v < 0 ? 0ull : static_cast<uint64_t>(v);
    }();
    return n;
}

}  // namespace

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

std::vector<Box> InferenceEngine::infer_host(const float* h_chw, const Letterbox& lb, float conf,
                                             const std::vector<int>& allow) {
    Req r; r.src = h_chw; r.src_is_host = true; r.lb = lb; r.conf = conf; r.allow = &allow;
    auto fut = r.prom.get_future();
    { std::lock_guard<std::mutex> lk(m_); q_.push(&r); }
    cv_.notify_one();
    return fut.get();
}

void InferenceEngine::profile(int n, size_t backlog, size_t host, std::chrono::steady_clock::time_point t0,
                              std::chrono::steady_clock::time_point t1, std::chrono::steady_clock::time_point t2) {
    const uint64_t every = profile_every();
    if (!every) return;
    auto& p = prof_;
    const double copy = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double run = std::chrono::duration<double, std::milli>(t2 - t1).count();
    if (p.batches == 0) p.since = t0;
    p.copyMs += copy;
    p.copyMaxMs = std::max(p.copyMaxMs, copy);
    p.runMs += run;
    p.fill += static_cast<size_t>(n);
    p.fillMax = std::max(p.fillMax, static_cast<size_t>(n));
    p.backlogMax = std::max(p.backlogMax, backlog);
    p.items += static_cast<uint64_t>(n);
    p.host += host;
    p.frac[p.fracI] = (copy + run) > 0 ? static_cast<float>(copy / (copy + run)) : 0.f;
    p.fracI = (p.fracI + 1) % p.frac.size();
    p.fracN = std::min(p.fracN + 1, p.frac.size());
    if (++p.batches % every) return;

    auto tmp = p.frac;
    const size_t idx = static_cast<size_t>(0.99 * (p.fracN - 1));
    std::nth_element(tmp.begin(), tmp.begin() + idx, tmp.begin() + p.fracN);
    const double secs = std::chrono::duration<double>(t2 - p.since).count();
    // copy_ms runs until the whole batch is on the device. For device-to-device
    // copies that includes any preprocessing still queued ahead of them.
    char line[384];
    std::snprintf(line, sizeof(line),
                  "[engine] profile: batches=%llu copy_ms(mean/max)=%.3f/%.3f run_ms(mean)=%.3f "
                  "copy_frac_p99=%.3f fill(mean/max/cap)=%.1f/%zu/%d backlog_max=%zu host=%llu/%llu req/s=%.1f\n",
                  static_cast<unsigned long long>(p.batches), p.copyMs / every, p.copyMaxMs, p.runMs / every,
                  tmp[idx], static_cast<double>(p.fill) / every, p.fillMax, maxBatch_, p.backlogMax,
                  static_cast<unsigned long long>(p.host), static_cast<unsigned long long>(p.items),
                  secs > 0 ? p.items / secs : 0.0);
    emit_async(line);
    p.copyMs = p.copyMaxMs = p.runMs = 0;
    p.fill = p.fillMax = p.backlogMax = 0;
    p.items = p.host = 0;
    p.since = t2;
}

void InferenceEngine::loop() {
    while (true) {
        std::vector<Req*> batch;
        size_t backlog = 0;  // left queued after this batch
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
            backlog = q_.size();
        }
        const int N = static_cast<int>(batch.size());
        if (N == 0) continue;
        // A failed Run (ORT or CUDA) must reach every caller in the batch as an
        // exception, not take the process down from this thread.
        try {

        // Assemble a contiguous [N,3,net,net] batch from each request's tensor.
        // A failed copy is a CUDA fault (they are sticky); running on would feed
        // the model stale data, so it fails the batch like a failed Run.
        const auto t0 = std::chrono::steady_clock::now();
        size_t host = 0;
        for (int i = 0; i < N; ++i) {
            host += batch[i]->src_is_host;
            const cudaError_t ce = cudaMemcpy(static_cast<float*>(d_batch_) + static_cast<size_t>(i) * per_,
                                              batch[i]->src, per_ * sizeof(float),
                                              batch[i]->src_is_host ? cudaMemcpyHostToDevice : cudaMemcpyDeviceToDevice);
            if (ce != cudaSuccess)
                throw std::runtime_error(std::string("batch copy failed: ") + cudaGetErrorString(ce));
        }
        // A device-to-device copy returns before it has run, and ONNX Runtime uses
        // a stream of its own that is not ordered after it. Without this wait the
        // model can read the previous batch.
        const cudaError_t we = cudaStreamSynchronize(nullptr);
        if (we != cudaSuccess)
            throw std::runtime_error(std::string("batch copy failed: ") + cudaGetErrorString(we));
        const auto t1 = std::chrono::steady_clock::now();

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
        profile(N, backlog, host, t0, t1, std::chrono::steady_clock::now());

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
