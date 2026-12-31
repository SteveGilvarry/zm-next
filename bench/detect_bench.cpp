// detect_bench: runs a detector on still pictures, on any execution provider (CPU,
// CUDA, DirectML, OpenVINO), with the plugins' own preprocessing and decoding
// (detect_session.hpp). It reports the latency on one picture, or with --images
// writes what it finds in many, for score_coco.py to score.
//
// Built with -DZM_BUILD_BENCH=ON. On Windows, from a vcvars64 shell, e.g.:
//   cl /nologo /EHsc /std:c++20 /O2 ^
//      /I "%ORT%\include" /I "..\plugins\detect_onnx" /I "%NLOHMANN%\include" ^
//      detect_bench.cpp ..\plugins\detect_onnx\detect_model.cpp /Fe:detect_bench.exe ^
//      /link /LIBPATH:"%ORT%\lib" onnxruntime.lib
//
// Usage:
//   detect_bench --model yolo.onnx --image people.jpg --ep cpu|cuda|dml|openvino
//                [--device 0] [--ov-device GPU|NPU|CPU] [--iters 50] [--warmup 5]
//                [--size 640] [--conf 0.25] [--format auto] [--threads 1] [--stretch]
//   detect_bench --model yolo.onnx --images list.txt --out found.tsv --conf 0.001 ...
//
// --stretch fills the model's square instead of keeping the picture's proportions.
// The plugins never do that; it shows what the padding costs a model trained that way.

// Keep <windows.h> (pulled in by the DirectML/D3D12 headers) from defining the
// min/max macros that break std::min/std::max in detect_postprocess.hpp.
#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#endif

#include <onnxruntime_cxx_api.h>
#ifdef ZM_WITH_DIRECTML
#include <dml_provider_factory.h>
#endif

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include "detect_session.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>
#include <array>
#include <unordered_map>

using namespace zm::detect;
using clk = std::chrono::high_resolution_clock;

static const std::array<const char*, 80> kCoco = {
    "person","bicycle","car","motorcycle","airplane","bus","train","truck","boat",
    "traffic light","fire hydrant","stop sign","parking meter","bench","bird","cat",
    "dog","horse","sheep","cow","elephant","bear","zebra","giraffe","backpack",
    "umbrella","handbag","tie","suitcase","frisbee","skis","snowboard","sports ball",
    "kite","baseball bat","baseball glove","skateboard","surfboard","tennis racket",
    "bottle","wine glass","cup","fork","knife","spoon","bowl","banana","apple",
    "sandwich","orange","broccoli","carrot","hot dog","pizza","donut","cake","chair",
    "couch","potted plant","bed","dining table","toilet","tv","laptop","mouse",
    "remote","keyboard","cell phone","microwave","oven","toaster","sink","refrigerator",
    "book","clock","vase","scissors","teddy bear","hair drier","toothbrush"};

struct Args {
    std::string model, image, images, out, format, ep = "cpu", ov_device = "GPU";
    int device = 0, iters = 50, warmup = 5, size = 640, threads = 1;
    float conf = 0.25f;
    bool stretch = false;
};

// A picture as the preprocessing leaves it. sx, sy take its boxes back to the file's
// size when it was stretched.
struct Picture {
    std::vector<float> chw;
    Letterbox lb;
    float sx = 1, sy = 1;
};

static bool load(const std::string& file, int net, bool stretch, Picture& p) {
    int w = 0, h = 0, c = 0;
    unsigned char* img = stbi_load(file.c_str(), &w, &h, &c, 3);
    if (!img) { std::fprintf(stderr, "failed to load image %s\n", file.c_str()); return false; }
    std::vector<uint8_t> square;
    if (stretch) {
        square.resize(static_cast<size_t>(3) * net * net);
        const auto at = [&](int x, int y, int k) { return static_cast<float>(img[(static_cast<size_t>(std::clamp(y, 0, h - 1)) * w + std::clamp(x, 0, w - 1)) * 3 + k]); };
        for (int y = 0; y < net; ++y)
            for (int x = 0; x < net; ++x) {
                const float fx = (x + 0.5f) * w / net - 0.5f, fy = (y + 0.5f) * h / net - 0.5f;
                const int x0 = static_cast<int>(std::floor(fx)), y0 = static_cast<int>(std::floor(fy));
                const float ax = fx - x0, ay = fy - y0;
                for (int k = 0; k < 3; ++k)
                    square[(static_cast<size_t>(y) * net + x) * 3 + k] = static_cast<uint8_t>(std::lround(
                        (at(x0, y0, k) * (1 - ax) + at(x0 + 1, y0, k) * ax) * (1 - ay) +
                        (at(x0, y0 + 1, k) * (1 - ax) + at(x0 + 1, y0 + 1, k) * ax) * ay));
            }
        p.sx = static_cast<float>(w) / net;
        p.sy = static_cast<float>(h) / net;
    }
    p.lb = stretch ? compute_letterbox(net, net, net) : compute_letterbox(w, h, net);
    p.chw.resize(static_cast<size_t>(3) * net * net);
    letterbox_rgb_to_chw(stretch ? square.data() : img, p.lb, p.chw.data());
    stbi_image_free(img);
    return true;
}

static Args parse(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        auto val = [&]() { return (i + 1 < argc) ? argv[++i] : ""; };
        if (k == "--model") a.model = val();
        else if (k == "--image") a.image = val();
        else if (k == "--images") a.images = val();
        else if (k == "--out") a.out = val();
        else if (k == "--format") a.format = val();
        else if (k == "--threads") a.threads = std::atoi(val());
        else if (k == "--stretch") a.stretch = true;
        else if (k == "--ep") a.ep = val();
        else if (k == "--device") a.device = std::atoi(val());
        else if (k == "--ov-device") a.ov_device = val();
        else if (k == "--iters") a.iters = std::atoi(val());
        else if (k == "--warmup") a.warmup = std::atoi(val());
        else if (k == "--size") a.size = std::atoi(val());
        else if (k == "--conf") a.conf = static_cast<float>(std::atof(val()));
    }
    return a;
}

int main(int argc, char** argv) {
    Args a = parse(argc, argv);
    if (a.model.empty() || a.image.empty() == a.images.empty() || a.images.empty() != a.out.empty()) {
        std::fprintf(stderr, "usage: detect_bench --model M.onnx (--image I.jpg | --images list.txt --out found.tsv) "
                             "--ep cpu|cuda|dml|openvino [--ov-device GPU|NPU|CPU] [--iters N] [--size 640] "
                             "[--conf 0.25] [--format auto] [--threads 1] [--stretch]\n");
        return 2;
    }

    // ── ORT session with the requested EP ────────────────────────────────────
    Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "detect_bench");
    Ort::SessionOptions so;
    so.SetIntraOpNumThreads(a.threads);
    so.SetGraphOptimizationLevel(ORT_ENABLE_ALL);

    std::string ep_label = a.ep;
    if (a.ep == "dml" || a.ep == "directml") {
#ifdef ZM_WITH_DIRECTML
        so.DisableMemPattern();
        so.SetExecutionMode(ORT_SEQUENTIAL);
        Ort::ThrowOnError(OrtSessionOptionsAppendExecutionProvider_DML(
            static_cast<OrtSessionOptions*>(so), a.device));
        ep_label = "DirectML(device " + std::to_string(a.device) + ")";
#else
        std::fprintf(stderr, "built without ZM_WITH_DIRECTML\n"); return 3;
#endif
    } else if (a.ep == "openvino") {
        // ORT OpenVINO EP (requires an ORT built with OpenVINO support).
        std::unordered_map<std::string, std::string> ov;
        ov["device_type"] = a.ov_device;   // GPU / NPU / CPU
        so.AppendExecutionProvider("OpenVINO", ov);
        ep_label = "OpenVINO(" + a.ov_device + ")";
    } else if (a.ep == "cuda") {
        OrtCUDAProviderOptions cu{};
        cu.device_id = a.device;
        so.AppendExecutionProvider_CUDA(cu);
        ep_label = "CUDA(device " + std::to_string(a.device) + ")";
    } // else: default CPU EP

#ifdef _WIN32
    const std::wstring path(a.model.begin(), a.model.end());
#else
    const std::string& path = a.model;
#endif
    Ort::Session session(env, path.c_str(), so);
    const DetectModel model = identify(session, a.size, a.format);
    std::printf("ep: %s  model: %s\n", ep_label.c_str(), family_name(model.family));
    std::vector<float> scratch;
    const auto run = [&](const Picture& p, float conf) {
        auto boxes = run_on_host(session, model, p.chw.data(), p.lb, conf, {}, scratch);
        for (auto& b : boxes) { b.x *= p.sx; b.w *= p.sx; b.y *= p.sy; b.h *= p.sy; }
        return boxes;
    };

    if (!a.images.empty()) {
        // One detection per line, for score_coco.py: file, class, confidence, x, y, w, h.
        std::ifstream list(a.images);
        std::ofstream out(a.out);
        if (!list || !out) { std::fprintf(stderr, "cannot open %s or %s\n", a.images.c_str(), a.out.c_str()); return 1; }
        std::string name;
        for (int n = 1; std::getline(list, name); ++n) {
            Picture p;
            if (!load(name, a.size, a.stretch, p)) return 1;
            for (const auto& b : run(p, a.conf))
                out << name << '\t' << b.class_id << '\t' << b.confidence << '\t' << b.x << '\t' << b.y << '\t' << b.w << '\t' << b.h << '\n';
            if (n % 500 == 0) std::printf("%d pictures\n", n);
        }
        return 0;
    }

    Picture p;
    if (!load(a.image, a.size, a.stretch, p)) return 1;
    std::vector<Box> boxes;
    for (int i = 0; i < std::max(1, a.warmup); ++i) boxes = run(p, a.conf);

    std::printf("detections (conf>=%.2f): %zu\n", a.conf, boxes.size());
    int people = 0;
    for (const auto& b : boxes) {
        const char* name = (b.class_id >= 0 && b.class_id < 80) ? kCoco[b.class_id] : "?";
        if (b.class_id == 0) ++people;
        std::printf("  %-14s conf=%.3f  bbox=[%.0f,%.0f,%.0f,%.0f]\n",
                    name, b.confidence, b.x, b.y, b.w, b.h);
    }
    std::printf("person count: %d\n", people);

    // ── Timed runs ───────────────────────────────────────────────────────────
    std::vector<double> ms;
    ms.reserve(a.iters);
    for (int i = 0; i < a.iters; ++i) {
        auto t0 = clk::now();
        run(p, a.conf);
        auto t1 = clk::now();
        ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    std::sort(ms.begin(), ms.end());
    double sum = 0; for (double v : ms) sum += v;
    double mean = sum / ms.size();
    std::printf("\nlatency over %d iters (ms): min=%.2f  p50=%.2f  mean=%.2f  p90=%.2f  max=%.2f\n",
                a.iters, ms.front(), ms[ms.size() / 2], mean,
                ms[(size_t)(ms.size() * 0.9)], ms.back());
    std::printf("throughput: %.1f infer/s\n", 1000.0 / mean);
    return 0;
}
