#include "plate_models.hpp"

#include "../common/ort_path.hpp"
#include "zm_plugin.h"

#include <onnxruntime_cxx_api.h>
#ifdef __APPLE__
#include <coreml_provider_factory.h>
#endif

#include <algorithm>
#include <array>
#include <stdexcept>

namespace zm::lpr {
namespace {

using Shape = std::vector<int64_t>;

std::string text(const Shape& s) {
    std::string out = "[";
    for (size_t i = 0; i < s.size(); ++i) {
        if (i) out += ',';
        out += s[i] < 0 ? "n" : std::to_string(s[i]);
    }
    return out + "]";
}

const char* text(ONNXTensorElementDataType t) {
    switch (t) {
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT: return "float ";
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8: return "uint8 ";
        default: return "other type ";
    }
}

struct Port {
    std::string name;
    Shape shape;
    ONNXTensorElementDataType type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    std::string str() const { return text(type) + text(shape); }
};

struct Model {
    std::unique_ptr<Ort::Session> session;
    Port in;
    std::vector<Port> outs;

    Ort::Value run(Ort::Value& input, const Port& out) {
        const char* in_name = in.name.c_str();
        const char* out_name = out.name.c_str();
        auto got = session->Run(Ort::RunOptions{nullptr}, &in_name, &input, 1, &out_name, 1);
        return std::move(got.at(0));
    }
};

Port port(const std::string& name, const Ort::TypeInfo& info) {
    Port p;
    p.name = name;
    if (info.GetONNXType() == ONNX_TYPE_TENSOR) {
        const auto t = info.GetTensorTypeAndShapeInfo();
        p.shape = t.GetShape();
        p.type = t.GetElementType();
    }
    return p;
}

Ort::SessionOptions options(const std::string& ep) {
    const auto plain = [] {
        Ort::SessionOptions o;
        o.SetIntraOpNumThreads(1);
        o.SetGraphOptimizationLevel(ORT_ENABLE_ALL);
        return o;
    };
    auto o = plain();
    if (ep == "cpu") return o;
    try {
        if (ep == "cuda") {
            OrtCUDAProviderOptions cuda{};
            o.AppendExecutionProvider_CUDA(cuda);
            return o;
        }
#ifdef __APPLE__
        if (ep == "coreml") {
            Ort::ThrowOnError(OrtSessionOptionsAppendExecutionProvider_CoreML(static_cast<OrtSessionOptions*>(o), 0));
            return o;
        }
#endif
        ZM_LOG_WARN("lpr: ep '%s' is not available here, using the CPU", ep.c_str());
    } catch (const std::exception& e) {
        ZM_LOG_WARN("lpr: ep '%s' is not available, using the CPU: %s", ep.c_str(), e.what());
    }
    return plain();
}

Model load(Ort::Env& env, const std::string& path, const Ort::SessionOptions& opts) {
    Model m;
    try {
        m.session = std::make_unique<Ort::Session>(env, zm::ort_path(path).c_str(), opts);
        Ort::AllocatorWithDefaultOptions alloc;
        if (m.session->GetInputCount() == 1)
            m.in = port(m.session->GetInputNameAllocated(0, alloc).get(), m.session->GetInputTypeInfo(0));
        for (size_t i = 0; i < m.session->GetOutputCount(); ++i)
            m.outs.push_back(port(m.session->GetOutputNameAllocated(i, alloc).get(), m.session->GetOutputTypeInfo(i)));
    } catch (const std::exception& e) {
        throw std::runtime_error("can't load '" + path + "': " + e.what());
    }
    return m;
}

[[noreturn]] void wrong(const std::string& path, const char* job, const char* what, const std::string& found,
                        const char* wanted) {
    throw std::runtime_error("'" + path + "' is not a " + job + ": its " + what + " is " + found + ", wanted " + wanted);
}

bool fits(const Shape& s, const Shape& want) {   // -1 in `want` takes anything
    if (s.size() != want.size()) return false;
    for (size_t i = 0; i < s.size(); ++i)
        if (want[i] >= 0 && s[i] != want[i]) return false;
    return true;
}

class OrtPlateModels final : public PlateModels {
public:
    OrtPlateModels(const std::string& finder, const std::string& reader, const std::string& ep)
        : env_(ORT_LOGGING_LEVEL_WARNING, "lpr"), memory_(Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault)) {
        const auto opts = options(ep);
        constexpr auto kFloat = ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;

        finder_ = load(env_, finder, opts);
        const auto& fin = finder_.in;
        if (finder_.outs.size() != 1 || finder_.outs[0].type != kFloat || !fits(finder_.outs[0].shape, {-1, 7}))
            wrong(finder, "plate finder", "output", finder_.outs.empty() ? "missing" : finder_.outs[0].str(), "float [n,7]");
        if (fin.type != kFloat || !fits(fin.shape, {-1, 3, -1, -1}) || fin.shape[2] <= 0 || fin.shape[2] != fin.shape[3])
            wrong(finder, "plate finder", "input", fin.str(), "float [1,3,N,N]");
        net_ = static_cast<int>(fin.shape[2]);

        reader_ = load(env_, reader, opts);
        const auto plate = std::find_if(reader_.outs.begin(), reader_.outs.end(), [](const Port& p) { return p.name == "plate"; });
        if (plate == reader_.outs.end() || plate->type != kFloat || !fits(plate->shape, {-1, kSlots, kClasses}))
            wrong(reader, "plate reader", "'plate' output", plate == reader_.outs.end() ? "missing" : plate->str(), "float [n,10,37]");
        plate_out_ = *plate;
        const auto& rin = reader_.in;
        if (rin.type != ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8 || !fits(rin.shape, {-1, -1, -1, 3}) || rin.shape[1] <= 0 || rin.shape[2] <= 0)
            wrong(reader, "plate reader", "input", rin.str(), "uint8 [n,H,W,3]");
        read_h_ = static_cast<int>(rin.shape[1]);
        read_w_ = static_cast<int>(rin.shape[2]);
    }

    std::vector<FoundPlate> find(const RgbImage& img, float min_score) override {
        std::vector<FoundPlate> found;
        if (img.w <= 0 || img.h <= 0) return found;
        std::vector<float> input(static_cast<size_t>(3) * net_ * net_);
        const Fit fit = letterbox_chw(img, net_, input.data());
        const std::array<int64_t, 4> shape{1, 3, net_, net_};
        auto tensor = Ort::Value::CreateTensor<float>(memory_, input.data(), input.size(), shape.data(), shape.size());
        const auto out = finder_.run(tensor, finder_.outs[0]);
        const auto rows = out.GetTensorTypeAndShapeInfo().GetShape();
        if (!fits(rows, {-1, 7})) throw std::runtime_error("plate finder returned " + text(rows));
        const float* row = out.GetTensorData<float>();
        for (int64_t i = 0; i < rows[0]; ++i, row += 7) {
            if (!(row[6] >= min_score)) continue;
            const auto back = [&](float v, int d, int size) { return std::clamp((v - d) / fit.scale, 0.f, static_cast<float>(size)); };
            const float x1 = back(row[1], fit.dx, img.w), y1 = back(row[2], fit.dy, img.h);
            const float x2 = back(row[3], fit.dx, img.w), y2 = back(row[4], fit.dy, img.h);
            if (x2 > x1 && y2 > y1) found.push_back({{x1, y1, x2 - x1, y2 - y1}, row[6]});
        }
        return found;
    }

    PlateProbs read(const RgbImage& plate) override {
        PlateProbs probs;
        if (plate.w <= 0 || plate.h <= 0) return probs;
        std::vector<uint8_t> input(static_cast<size_t>(read_w_) * read_h_ * 3);
        resize_hwc(plate, read_w_, read_h_, input.data());
        const std::array<int64_t, 4> shape{1, read_h_, read_w_, 3};
        auto tensor = Ort::Value::CreateTensor<uint8_t>(memory_, input.data(), input.size(), shape.data(), shape.size());
        const auto out = reader_.run(tensor, plate_out_);
        const auto got = out.GetTensorTypeAndShapeInfo().GetShape();
        if (!fits(got, {1, kSlots, kClasses})) throw std::runtime_error("plate reader returned " + text(got));
        const float* p = out.GetTensorData<float>();
        probs.slots = kSlots;
        probs.classes = kClasses;
        probs.p.assign(p, p + kSlots * kClasses);
        return probs;
    }

private:
    static constexpr int kSlots = 10, kClasses = 37;
    Ort::Env env_;
    Ort::MemoryInfo memory_;
    Model finder_, reader_;
    Port plate_out_;
    int net_ = 0, read_w_ = 0, read_h_ = 0;
};

}  // namespace

std::unique_ptr<PlateModels> load_plate_models(const std::string& detector, const std::string& reader,
                                               const std::string& ep, std::string& error) {
    try {
        auto models = std::make_unique<OrtPlateModels>(detector, reader, ep);
        // The first run on a GPU takes a second or more: do it now, not while frames wait.
        const RgbImage grey{64, 32, std::vector<uint8_t>(64 * 32 * 3, 114)};
        models->find(grey, 1);
        models->read(grey);
        return models;
    } catch (const std::exception& e) {
        error = e.what();
        return nullptr;
    }
}

}  // namespace zm::lpr
