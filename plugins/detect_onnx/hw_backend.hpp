#pragma once
// HwBackend — the "fused on-device" pattern as a swappable backend.
//
// Every accelerated detect stage does the same four things: hardware-decode to a
// device surface, (optionally) a cheap on-device motion check, preprocess the
// surface (or a crop) into a model input tensor, and run inference — all without a
// host round-trip. The vendor-specific part is only the interop glue. This
// interface captures the pattern once; a CUDA / Metal / OpenVINO / ROCm / DirectML
// implementation slots in behind it (chosen like an ONNX Runtime execution provider).
//
// Surfaces are owned across acquire()/release() so they survive crossing a thread
// queue (the call-scoped-surface problem); the fused single-thread case just
// acquire()s and release()s within one on_frame.
//
// (Lives next to detect for now since it reuses the detect postprocess types; it
// could move to core/ when a non-detect on-device plugin needs it too.)

#include "detect_postprocess.hpp"        // zm::detect::Box, Letterbox
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace zm::hw {

// Backend-agnostic decoded video surface. CUDA/HIP fill plane_ptr/linesize (raw
// device pointers); Metal/VAAPI carry the vendor object in `native` (CVPixelBuffer
// / VASurfaceID) and may leave plane_ptr zero. `owner` is a backend-private ref
// kept alive between acquire() and release().
struct Surface {
    uint32_t hw_type = 0;          // ZM_HW_* (CUDA/VAAPI/VTB/...)
    uint32_t pix_fmt = 0;          // native pixel format (e.g. NV12)
    int width = 0, height = 0;
    uint64_t plane_ptr[4] = {0, 0, 0, 0};
    int linesize[4] = {0, 0, 0, 0};
    uint64_t native = 0;           // vendor surface object
    void* owner = nullptr;         // backend-private lifetime ref
};

struct Region { int x = 0, y = 0, w = 0, h = 0; };

using Detection = zm::detect::Box;   // source-pixel xywh + confidence + class_id

// A device-resident, preprocessed CHW input tensor produced by a backend. `ptr` is
// opaque (device pointer / backend handle); `lb` maps the model output back to
// source pixels. Valid until the next preprocess() on the same thread.
struct DeviceTensor {
    void* ptr = nullptr;
    int net = 0;
    zm::detect::Letterbox lb;
    int org_x = 0, org_y = 0;   // where in the surface the picture was cropped from; infer()'s boxes
                                // are relative to it (detect_run.hpp adds it back)
    bool valid() const { return ptr != nullptr; }
};

// Motion-gate tunables, the same across backends. 0 = keep the backend's default.
// The gate downsamples luma into a grid of `downsample`-px cells, diffs each cell
// against the previous frame, and fires when at least `min_cells` cells moved by
// more than `pixel_threshold`. Defaults: 8 px cells, threshold 25 (Vulkan 18),
// min_cells = max(8, cells/400), luma_jump off, 8 regions.
struct MotionParams {
    int downsample = 0;       // grid cell size in source pixels
    int pixel_threshold = 0;  // per-cell |luma diff| that counts as changed
    int min_cells = 0;        // changed cells needed before the gate fires
    int luma_jump = 0;        // suppress a frame whose mean luma jumps by more than this (exposure change)
    int max_regions = 0;      // cap for the multi-region path
    int regions = 0;          // 1 = one region per mover instead of one merged box (CUDA); there
                              // min_cells is the size a single mover needs, not the frame total,
                              // and defaults to default_mover_cells()
};

// What the gate measured on the last motion() call. hist[d] counts the grid
// cells whose luma moved by d since the previous frame (last bin: d >= 63).
struct MotionStats {
    static constexpr int kBins = 64;
    int cells = 0;                 // grid cells compared
    int changed = 0;               // cells over the threshold in force
    unsigned int hist[kBins] = {};
};

// Default min_cells for the one-box gate and for the per-mover gate. The second
// is what agreed best with zmc and with moving objects on 4K road footage
// (docs/Performance.md): 16 cells at 3840x2160 with 8 px cells.
inline int default_gate_cells(int cells) { return cells / 400 > 8 ? cells / 400 : 8; }
inline int default_mover_cells(int cells) { return cells / 8000 > 2 ? cells / 8000 : 2; }

class HwBackend {
public:
    virtual ~HwBackend() = default;
    virtual const char* name() const = 0;

    // Backend-specific options, set before load_model(). Returns false if the
    // backend doesn't know the key. "infer_endpoint" (cuda): run inference in the
    // zm-infer daemon at this socket path instead of a session in this process.
    virtual bool set_option(const std::string& /*key*/, const std::string& /*value*/) { return false; }

    // Where a backend reports status as plugin-event JSON (e.g. worker_degraded
    // when the inference daemon is unreachable). Set before load_model().
    virtual void set_event_sink(std::function<void(const std::string&)> /*sink*/) {}

    // Load the detection model, once. False when it can't be used; load_error() says
    // why, if the backend knows.
    virtual bool load_model(const zm::detect::ModelRef& model) = 0;
    const std::string& load_error() const { return load_error_; }

    // Apply gate tunables; backends that have no gate ignore it. May be called
    // again between motion() calls to retune.
    virtual void set_motion_params(const MotionParams&) {}

    // Take ownership of a decoded hw frame so it survives until release() (e.g.
    // across a StageRunner queue). For FFmpeg-backed surfaces av_frame is an AVFrame*.
    virtual Surface acquire(uint64_t av_frame) = 0;
    virtual void release(Surface& s) = 0;

    // Cheap on-device motion vs the previous frame: changed regions in source px.
    virtual std::vector<Region> motion(const Surface& s) = 0;

    // Statistics from the last motion() call, for a caller that tunes the gate.
    // False when the backend does not measure them.
    virtual bool motion_stats(MotionStats&) const { return false; }

    // Preprocess a (crop of a) surface into a device CHW tensor, RGB 0..1: infer()
    // converts it to whatever the model wants. crop {0,0,0,0} =
    // whole frame. Consume the tensor (infer) before the next preprocess on this thread.
    virtual DeviceTensor preprocess(const Surface& s, Region crop = {}) = 0;

    // Run inference on a device tensor; boxes are in source pixels from t.org_x/org_y.
    // Callers want detect() in detect_run.hpp.
    virtual std::vector<Detection> infer(const DeviceTensor& t, float conf,
                                         const std::vector<int>& allow = {}) = 0;

protected:
    std::string load_error_;
};

// Build a backend by name: "cuda" today (when ZM_WITH_CUDA); "metal" / "openvino" /
// "rocm" / "directml" are the planned seams. Returns nullptr if unavailable, so a
// caller can fall back (e.g. to the CPU path).
std::unique_ptr<HwBackend> make_backend(const std::string& kind);

}  // namespace zm::hw
