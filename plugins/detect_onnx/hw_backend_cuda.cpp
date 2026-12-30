#include "hw_backend.hpp"
#include "grid_motion.hpp"

#ifdef ZMP_WITH_CUDA

#include "detect_cuda.hpp"      // cuda_luma_grid, cuda_motion_bbox_gpudiff, cuda_preprocess_nv12
#include "detect_engine.hpp"    // shared batched InferenceEngine
#include "infer_remote.hpp"     // RemoteInferClient (zm-infer daemon)
#include <cuda_runtime.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cstdio>
#include <cstdlib>              // _Exit

extern "C" {
#include <libavutil/frame.h>    // av_frame_clone / av_frame_free  (surface lifetime)
}

namespace zm::hw {
namespace {

// CUDA implementation of the fused on-device pattern: NVDEC surface -> on-GPU motion
// -> on-GPU preprocess -> shared batched ORT/CUDA inference. Decode + the kernels +
// the engine were already built and benchmarked; this just expresses them through
// the backend interface so Metal/OpenVINO/ROCm can be added the same way.
class CudaBackend : public HwBackend {
public:
    ~CudaBackend() override {
        if (gpuDiff_) { zm::detect::gpudiff_state_destroy(gpuDiff_); gpuDiff_ = nullptr; }
        if (hostChw_) cudaFreeHost(hostChw_);
    }

    bool set_option(const std::string& key, const std::string& value) override {
        if (key == "infer_endpoint") { endpoint_ = value; return true; }
        return false;
    }
    void set_event_sink(std::function<void(const std::string&)> sink) override { sink_ = std::move(sink); }

    const char* name() const override { return "cuda"; }

    bool load_model(const zm::detect::ModelRef& model) override {
        model_ = model; net_ = model.net;
        if (!endpoint_.empty()) {
            // Remote inference: no ONNX Runtime session in this process. The daemon
            // loads the model when the client registers, on the first inference.
            zm::infer::RemoteInferClient::Config rc;
            rc.endpoint = endpoint_; rc.model = model_;
            rc.on_state = [this](bool up, const std::string& why) {
                if (!sink_) return;
                sink_(nlohmann::json{{"type", "worker_degraded"}, {"component", "zm-infer"},
                                     {"effect", "detections_dropped"}, {"degraded", !up},
                                     {"reason", why}}.dump());
            };
            remote_ = std::make_unique<zm::infer::RemoteInferClient>(std::move(rc));
            return cudaMallocHost(&hostChw_, static_cast<size_t>(3) * net_ * net_ * sizeof(float)) == cudaSuccess;
        }
        try { zm::detect::InferenceEngine::get(model_); return true; }   // loads the shared session
        catch (const std::exception& e) { load_error_ = e.what(); return false; }
    }

    // av_frame_clone() refs the same GPU surface, so it outlives the decoder's
    // call-scoped AVFrame and could even cross a queue. release() drops the ref.
    Surface acquire(uint64_t av_frame) override {
        Surface s;
        AVFrame* src = reinterpret_cast<AVFrame*>(av_frame);
        if (!src) return s;
        AVFrame* held = av_frame_clone(src);
        if (!held) return s;
        s.owner = held;
        s.hw_type = 1;  // ZM_HW_CUDA
        s.width = held->width; s.height = held->height;
        for (int i = 0; i < 4; ++i) {
            s.plane_ptr[i] = reinterpret_cast<uint64_t>(held->data[i]);
            s.linesize[i] = held->linesize[i];
        }
        s.native = reinterpret_cast<uint64_t>(held);
        return s;
    }

    void release(Surface& s) override {
        if (s.owner) { AVFrame* f = static_cast<AVFrame*>(s.owner); av_frame_free(&f); s.owner = nullptr; }
    }

    void set_motion_params(const MotionParams& p) override { gate_.set(p); }

    // Motion gate. One region per mover: the grid is sampled on the device, copied back
    // (32 KB in 1080p, 130 KB in 4K) and compared here. One box around everything:
    // the device compares it too, and only a ~24 B verdict crosses PCIe.
    std::vector<Region> motion(const Surface& s) override {
        if (!s.plane_ptr[0]) return {};
        const int ds = gate_.cell_for(s.height);
        if (gate_.per_mover) {
            zm::detect::cuda_luma_grid(s.plane_ptr[0], s.linesize[0], s.width, s.height, ds, grid_);
            auto regions = motion_.compare(grid_.data(), s.width, s.height, gate_);
            stats_ = motion_.stats();
            return regions;
        }

        if (!gpuDiff_) gpuDiff_ = zm::detect::gpudiff_state_create();
        stats_.cells = (s.width / ds) * (s.height / ds);
        const auto m = zm::detect::cuda_motion_bbox_gpudiff(
            s.plane_ptr[0], s.linesize[0], s.width, s.height, gpuDiff_, ds, gate_.threshold,
            gate_.min_cells > 0 ? gate_.min_cells : motion::default_gate_cells(stats_.cells), gate_.luma_jump, stats_.hist);
        stats_.changed = m.changed;
        if (!m.active) return {};
        return { Region{m.x, m.y, m.w, m.h} };
    }

    bool motion_stats(MotionStats& out) const override {
        out = stats_;
        return out.cells > 0;
    }

    DeviceTensor preprocess(const Surface& s, Region crop) override {
        DeviceTensor t; t.net = net_;
        if (!s.plane_ptr[0] || !s.plane_ptr[1]) return t;
        const float* d = zm::detect::cuda_preprocess_nv12(
            s.plane_ptr[0], s.linesize[0], s.plane_ptr[1], s.linesize[1],
            s.width, s.height, net_, t.lb, crop.x, crop.y, crop.w, crop.h);
        t.ptr = const_cast<float*>(d);
        if (crop.w > 0 && crop.h > 0) { t.org_x = crop.x & ~1; t.org_y = crop.y & ~1; }  // as the call rounds it
        return t;
    }

    std::vector<Detection> infer(const DeviceTensor& t, float conf,
                                 const std::vector<int>& allow) override {
        if (!t.ptr) return {};
        if (remote_) {
            // One device-to-host copy of the preprocessed tensor into pinned memory,
            // then over the socket. A down or late daemon drops this detection.
            if (!hostChw_) return {};
            const cudaError_t ce = cudaMemcpy(hostChw_, t.ptr, static_cast<size_t>(3) * net_ * net_ * sizeof(float),
                                              cudaMemcpyDeviceToHost);
            if (ce != cudaSuccess) {
                // Not a dropped frame but a CUDA fault, and they are sticky: say
                // so, and after a few in a row exit so zm-api restarts the worker
                // with a fresh context rather than run on with detection dead.
                std::fprintf(stderr, "[detect/cuda] copying the tensor for zm-infer failed: %s\n",
                             cudaGetErrorString(ce));
                if (++d2hFails_ >= kMaxD2hFails) {
                    std::fprintf(stderr, "[detect/cuda] %d failed copies in a row; exiting for a restart\n", d2hFails_);
                    std::_Exit(70);
                }
                return {};
            }
            d2hFails_ = 0;
            auto boxes = remote_->infer(static_cast<const float*>(hostChw_), t.lb, conf, allow);
            return boxes ? std::move(*boxes) : std::vector<Detection>{};
        }
        return zm::detect::InferenceEngine::get(model_)
            .infer(static_cast<const float*>(t.ptr), t.lb, conf, allow);
    }

private:
    zm::detect::ModelRef model_;
    int net_ = 640;
    std::string endpoint_;                                 // zm-infer socket; empty = local session
    std::unique_ptr<zm::infer::RemoteInferClient> remote_;
    void* hostChw_ = nullptr;                              // pinned D2H staging for remote inference
    static constexpr int kMaxD2hFails = 5;
    int d2hFails_ = 0;                                     // failed staging copies in a row
    std::function<void(const std::string&)> sink_;
    GridMotion::Params gate_;
    GridMotion motion_;                            // one region per mover
    std::vector<uint8_t> grid_;
    zm::detect::GpuDiffState* gpuDiff_ = nullptr;  // one box: the previous grid, on the device
    MotionStats stats_;                            // last motion() call
};

}  // namespace

// Narrow factory entry the shared make_backend() (hw_backend.cpp) dispatches to.
// CudaBackend stays unchanged; only the make_backend() symbol moved out so the
// "metal"/"openvino"/"vaapi" backends can live in their own TUs without colliding.
std::unique_ptr<HwBackend> make_cuda_backend() {
    return std::make_unique<CudaBackend>();
}

}  // namespace zm::hw

#endif  // ZMP_WITH_CUDA — when off, this TU is empty; hw_backend.cpp owns the factory.
