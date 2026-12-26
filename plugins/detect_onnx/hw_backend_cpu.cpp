// hw_backend_cpu.cpp - detection without a GPU in this process: the picture is
// decoded in software, gated on its luma and, where something moved, sent to the
// zm-infer daemon. For small streams, where a CUDA context costs far more memory
// than the decoding costs CPU. It has no model of its own, so it needs
// infer_endpoint.

#include "hw_backend.hpp"

#ifdef ZM_WITH_CPU_BACKEND

#include "cpu_picture.hpp"
#include "grid_motion.hpp"
#include "infer_remote.hpp"

#include <nlohmann/json.hpp>

#include <cstdio>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

namespace zm::hw {
namespace {

class CpuBackend : public HwBackend {
public:
    const char* name() const override { return "cpu"; }

    bool set_option(const std::string& key, const std::string& value) override {
        if (key != "infer_endpoint") return false;
        endpoint_ = value;
        return true;
    }
    void set_event_sink(std::function<void(const std::string&)> sink) override { sink_ = std::move(sink); }

    bool load_model(const std::string& path, int net) override {
        if (endpoint_.empty()) {
            std::fprintf(stderr, "[detect/cpu] hw=cpu needs infer_endpoint (a zm-infer daemon)\n");
            return false;
        }
        net_ = net;
        zm::infer::RemoteInferClient::Config rc;
        rc.endpoint = endpoint_;
        rc.model_path = path;
        rc.net = net;
        rc.on_state = [this](bool up, const std::string& why) {
            if (!sink_) return;
            sink_(nlohmann::json{{"type", "worker_degraded"}, {"component", "zm-infer"},
                                 {"effect", "detections_dropped"}, {"degraded", !up}, {"reason", why}}.dump());
        };
        remote_ = std::make_unique<zm::infer::RemoteInferClient>(std::move(rc));
        return true;
    }

    // A reference to the decoder's picture, not a copy.
    Surface acquire(uint64_t av_frame) override {
        Surface s;
        const auto* src = reinterpret_cast<const AVFrame*>(av_frame);
        if (!src || (src->format != AV_PIX_FMT_YUV420P && src->format != AV_PIX_FMT_YUVJ420P)) return s;
        AVFrame* held = av_frame_clone(src);
        if (!held) return s;
        s.owner = held;
        s.pix_fmt = static_cast<uint32_t>(held->format);
        s.width = held->width;
        s.height = held->height;
        return s;
    }
    void release(Surface& s) override {
        auto* f = static_cast<AVFrame*>(s.owner);
        av_frame_free(&f);
        s.owner = nullptr;
    }

    void set_motion_params(const MotionParams& p) override {
        if (p.downsample > 0) gate_.cell = p.downsample;
        if (p.pixel_threshold > 0) gate_.threshold = p.pixel_threshold;
        if (p.min_cells > 0) gate_.min_cells = p.min_cells;
        if (p.luma_jump > 0) gate_.luma_jump = p.luma_jump;
        if (p.max_regions > 0) gate_.max_regions = p.max_regions;
        if (p.regions > 0) gate_.per_mover = true;
    }
    std::vector<Region> motion(const Surface& s) override {
        const auto* f = static_cast<const AVFrame*>(s.owner);
        return motion_.update(f->data[0], f->linesize[0], f->width, f->height, gate_);
    }
    bool motion_stats(MotionStats& out) const override {
        out = motion_.stats();
        return out.cells > 0;
    }

    DeviceTensor preprocess(const Surface& s, Region crop) override {
        const auto* f = static_cast<const AVFrame*>(s.owner);
        const bool full = f->format == AV_PIX_FMT_YUVJ420P || f->color_range == AVCOL_RANGE_JPEG;
        const auto p = yuv420_to_chw({f->data[0], f->data[1], f->data[2], f->linesize[0], f->linesize[1], f->linesize[2],
                                      f->width, f->height, full}, crop, net_, chw_);
        DeviceTensor t;
        if (!p.ok) return t;
        t.ptr = chw_.data();
        t.net = net_;
        t.lb = p.lb;
        t.org_x = p.org_x;
        t.org_y = p.org_y;
        return t;
    }

    // A down or late daemon drops this detection and reports worker_degraded.
    std::vector<Detection> infer(const DeviceTensor& t, float conf, const std::vector<int>& allow) override {
        if (!remote_ || !t.ptr) return {};
        auto boxes = remote_->infer(static_cast<const float*>(t.ptr), t.lb, conf, allow);
        return boxes ? std::move(*boxes) : std::vector<Detection>{};
    }

private:
    int net_ = 640;
    std::string endpoint_;
    std::function<void(const std::string&)> sink_;
    std::unique_ptr<zm::infer::RemoteInferClient> remote_;
    GridMotion::Params gate_;
    GridMotion motion_;
    std::vector<float> chw_;
};

}  // namespace

std::unique_ptr<HwBackend> make_cpu_backend() { return std::make_unique<CpuBackend>(); }

}  // namespace zm::hw

#endif  // ZM_WITH_CPU_BACKEND
