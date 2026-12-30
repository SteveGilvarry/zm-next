#include "hw_backend.hpp"

#ifdef ZMP_WITH_CUDA

#include "detect_cuda.hpp"      // cuda_motion_bbox_gpudiff / cuda_motion_regions_cpudiff, cuda_preprocess_nv12
#include "detect_engine.hpp"    // shared batched InferenceEngine
#include "infer_remote.hpp"     // RemoteInferClient (zm-infer daemon)
#include <cuda_runtime.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cstdio>
#include <cstdlib>              // getenv (ZM_MOTION_REGIONS opt-in), _Exit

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

    void set_motion_params(const MotionParams& p) override {
        if (p.downsample > 0)      ds_ = p.downsample;
        if (p.pixel_threshold > 0) thr_ = p.pixel_threshold;
        if (p.min_cells > 0)       minCells_ = p.min_cells;
        if (p.max_regions > 0)     maxRegions_ = p.max_regions;
        if (p.regions > 0)         useRegions_ = true;
    }

    // Motion gate. DEFAULT: cuda_motion_bbox_gpudiff — fully GPU-resident (downsample
    // AND diff on the device, prev grid stays device-resident, only a ~24B verdict
    // crosses PCIe), returning ONE merged ROI. MotionParams.regions (or
    // ZM_MOTION_REGIONS=1) selects cuda_motion_regions_cpudiff instead, which copies
    // the grid back and runs connected components on the CPU for one box per mover.
    std::vector<Region> motion(const Surface& s) override {
        if (!s.plane_ptr[0]) return {};
        if (minCells_ <= 0) {
            const int cells = (s.width / ds_) * (s.height / ds_);
            minCells_ = useRegions_ ? default_mover_cells(cells) : default_gate_cells(cells);
        }

        static const bool envRegions = []{ const char* e = getenv("ZM_MOTION_REGIONS"); return e && *e == '1'; }();
        if (useRegions_ || envRegions) {
            auto regions = zm::detect::cuda_motion_regions_cpudiff(s.plane_ptr[0], s.linesize[0], s.width, s.height,
                                                           prevGrid_, ds_, thr_, minCells_, maxRegions_);
            std::vector<Region> out; out.reserve(regions.size());
            for (auto& m : regions) out.push_back({m.x, m.y, m.w, m.h});
            return out;
        }

        if (!gpuDiff_) gpuDiff_ = zm::detect::gpudiff_state_create();
        auto m = zm::detect::cuda_motion_bbox_gpudiff(s.plane_ptr[0], s.linesize[0], s.width, s.height,
                                                      gpuDiff_, ds_, thr_, minCells_, 0, stats_.hist);
        stats_.cells = (s.width / ds_) * (s.height / ds_);
        stats_.changed = m.changed;
        haveStats_ = true;
        if (!m.active) return {};
        return { Region{m.x, m.y, m.w, m.h} };
    }

    bool motion_stats(MotionStats& out) const override {
        if (!haveStats_) return false;
        out = stats_;
        return true;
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
    std::vector<uint8_t> prevGrid_;            // per-instance motion state (regions opt-in path)
    zm::detect::GpuDiffState* gpuDiff_ = nullptr;  // device-resident prev grid (default gpudiff path), lazily created
    int ds_ = 8, thr_ = 25, minCells_ = 0, maxRegions_ = 8;
    bool useRegions_ = false;
    MotionStats stats_;                        // last gpudiff call
    bool haveStats_ = false;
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
