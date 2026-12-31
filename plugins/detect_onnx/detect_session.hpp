#pragma once
// detect_session.hpp - running any detector detect_model.hpp knows on an ONNX
// Runtime session. Every ONNX Runtime path goes through here: the CPU, CoreML,
// DirectML and OpenVINO providers on host memory, and CUDA on device memory.

#include "detect_model.hpp"

#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <array>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef ZMP_WITH_CUDA
#include "detect_cuda.hpp"   // launch_normalise
#include <cuda_runtime.h>
#endif

namespace zm::detect {

namespace session_detail {

inline TensorDesc describe(std::string name, const Ort::TypeInfo& type) {
    TensorDesc t;
    t.name = std::move(name);
    t.type = TensorDesc::Type::Other;
    if (type.GetONNXType() != ONNX_TYPE_TENSOR) return t;
    const auto info = type.GetTensorTypeAndShapeInfo();
    const auto e = info.GetElementType();
    if (e == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) t.type = TensorDesc::Type::Float;
    if (e == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64) t.type = TensorDesc::Type::Int64;
    t.shape = info.GetShape();
    return t;
}

inline std::vector<const char*> c_strs(const std::vector<std::string>& names) {
    std::vector<const char*> out;
    for (const auto& n : names) out.push_back(n.c_str());
    return out;
}

// D-FINE's second input: the picture size to give the boxes in. Net space, like the
// other models, so that one letterbox maps them all back.
inline std::vector<int64_t> size_input(int net, int count) {
    return std::vector<int64_t>(static_cast<size_t>(count) * 2, net);
}
inline Ort::Value size_tensor(std::vector<int64_t>& sizes) {
    const std::array<int64_t, 2> shape{static_cast<int64_t>(sizes.size()) / 2, 2};
    return Ort::Value::CreateTensor<int64_t>(Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault),
                                             sizes.data(), sizes.size(), shape.data(), shape.size());
}

inline Ort::Value picture_tensor(const Ort::MemoryInfo& mem, float* chw, int net, int count) {
    const std::array<int64_t, 4> shape{count, 3, net, net};
    return Ort::Value::CreateTensor<float>(mem, chw, static_cast<size_t>(count) * 3 * net * net, shape.data(), shape.size());
}

// Run a blank picture to learn the output sizes the file leaves open.
inline void measure_outputs(Ort::Session& s, ModelDesc& d, int net) {
    std::vector<float> blank(static_cast<size_t>(3) * net * net);
    auto sizes = size_input(net, 1);
    std::vector<std::string> in, out;
    std::vector<Ort::Value> values;
    for (const auto& t : d.inputs) {
        if (t.type == TensorDesc::Type::Float && t.shape.size() == 4)
            values.push_back(picture_tensor(Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault), blank.data(), net, 1));
        else if (t.type == TensorDesc::Type::Int64 && t.shape.size() == 2) values.push_back(size_tensor(sizes));
        else return;   // not a detector we know; identify_model() says so
        in.push_back(t.name);
    }
    for (const auto& t : d.outputs) out.push_back(t.name);
    const auto got = s.Run(Ort::RunOptions{nullptr}, c_strs(in).data(), values.data(), values.size(), c_strs(out).data(), out.size());
    for (size_t k = 0; k < got.size(); ++k) d.outputs[k].shape = got[k].GetTensorTypeAndShapeInfo().GetShape();
}

}  // namespace session_detail

// Tell ONNX Runtime that this session gets one picture at a time, for a model whose
// file leaves the batch size open. CoreML only takes the parts of a model whose sizes
// are known, so without this D-FINE runs on the processor. Call before making the session.
inline void one_picture_at_a_time(Ort::Env& env, const ORTCHAR_T* path, Ort::SessionOptions& so) {
    Ort::SessionOptions plain;
    plain.SetGraphOptimizationLevel(ORT_DISABLE_ALL);
    Ort::Session look(env, path, plain);
    for (size_t k = 0; k < look.GetInputCount(); ++k) {
        const auto type = look.GetInputTypeInfo(k);
        if (type.GetONNXType() != ONNX_TYPE_TENSOR) continue;
        const auto info = type.GetTensorTypeAndShapeInfo();
        const auto shape = info.GetShape();
        if (shape.empty() || shape[0] > 0) continue;
        std::vector<const char*> names(shape.size());
        info.GetSymbolicDimensions(names.data(), names.size());
        if (names[0] && *names[0]) Ort::ThrowOnError(Ort::GetApi().AddFreeDimensionOverrideByName(so, names[0], 1));
    }
}

// What the loaded model is and how to use it. Throws std::runtime_error saying why
// when it is not a detector we can read.
inline DetectModel identify(Ort::Session& s, int net, const std::string& format) {
    ModelDesc d;
    Ort::AllocatorWithDefaultOptions a;
    for (size_t k = 0; k < s.GetInputCount(); ++k)
        d.inputs.push_back(session_detail::describe(s.GetInputNameAllocated(k, a).get(), s.GetInputTypeInfo(k)));
    for (size_t k = 0; k < s.GetOutputCount(); ++k)
        d.outputs.push_back(session_detail::describe(s.GetOutputNameAllocated(k, a).get(), s.GetOutputTypeInfo(k)));
    if (const auto meta = s.GetModelMetadata().LookupCustomMetadataMapAllocated("rfdetr_inference", a)) d.rfdetr = meta.get();

    const auto open = [](const TensorDesc& t) {
        return t.shape.empty() || std::any_of(t.shape.begin() + 1, t.shape.end(), [](int64_t n) { return n <= 0; });
    };
    if (std::any_of(d.outputs.begin(), d.outputs.end(), open)) {
        ModelDesc sized = d;
        // The run fails when the input is the wrong size; identify_model() words that better.
        try { session_detail::measure_outputs(s, sized, net); d = sized; } catch (const Ort::Exception&) {}
    }
    return identify_model(d, net, format);
}

// The objects in picture `item` of a finished run.
inline std::vector<Box> decode_run(const DetectModel& m, const std::vector<Ort::Value>& outputs, int item,
                                   const Letterbox& lb, float conf, const std::vector<int>& allow) {
    std::vector<OutputView> views;
    for (const auto& v : outputs) {
        const auto info = v.GetTensorTypeAndShapeInfo();
        OutputView o;
        o.shape = info.GetShape();
        if (info.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) o.f = v.GetTensorData<float>();
        if (info.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64) o.i = v.GetTensorData<int64_t>();
        views.push_back(std::move(o));
    }
    return decode_output(m, views, item, lb, conf, allow);
}

// Run one picture (3*net*net floats, RGB 0..1) from host memory. `scratch` is where
// the model's own version of it goes; keep it between calls to save allocating.
inline std::vector<Box> run_on_host(Ort::Session& s, const DetectModel& m, const float* chw, const Letterbox& lb,
                                    float conf, const std::vector<int>& allow, std::vector<float>& scratch) {
    if (!m.norm.identity()) {
        scratch.resize(static_cast<size_t>(3) * m.net * m.net);
        normalise(m.norm, chw, m.net, scratch.data());
        chw = scratch.data();
    }
    auto sizes = session_detail::size_input(m.net, 1);
    std::vector<std::string> in{m.image_input};
    std::vector<Ort::Value> values;
    values.push_back(session_detail::picture_tensor(Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault),
                                                    const_cast<float*>(chw), m.net, 1));
    if (!m.size_input.empty()) {
        in.push_back(m.size_input);
        values.push_back(session_detail::size_tensor(sizes));
    }
    const auto out = s.Run(Ort::RunOptions{nullptr}, session_detail::c_strs(in).data(), values.data(), values.size(),
                           session_detail::c_strs(m.outputs).data(), m.outputs.size());
    return decode_run(m, out, 0, lb, conf, allow);
}

#ifdef ZMP_WITH_CUDA
// Turn `count` pictures in device memory into what the model wants, in place, and wait
// for that and whatever was queued before it. ONNX Runtime runs the model on its own
// stream, which nothing orders after the default stream the preprocessing kernels run
// on. Without this wait the model can read the buffer while it still holds the
// previous frame.
inline void ready_on_device(const DetectModel& m, float* chw, int count) {
    if (!m.norm.identity() && launch_normalise(chw, m.net, count, m.norm) != 0)
        throw std::runtime_error("normalise kernel launch failed");
    const cudaError_t e = cudaStreamSynchronize(nullptr);
    if (e != cudaSuccess) throw std::runtime_error(std::string("preprocessing failed: ") + cudaGetErrorString(e));
}

// Run `count` pictures that ready_on_device() prepared, with no copy through the host.
// The outputs are small and come back in host memory.
inline std::vector<Ort::Value> run_on_device(Ort::Session& s, const DetectModel& m, float* chw, int count) {
    Ort::Value pictures = session_detail::picture_tensor(Ort::MemoryInfo("Cuda", OrtArenaAllocator, 0, OrtMemTypeDefault),
                                                         chw, m.net, count);
    auto sizes = session_detail::size_input(m.net, count);
    Ort::Value size = session_detail::size_tensor(sizes);
    Ort::IoBinding b(s);
    b.BindInput(m.image_input.c_str(), pictures);
    if (!m.size_input.empty()) b.BindInput(m.size_input.c_str(), size);
    const auto host = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    for (const auto& o : m.outputs) b.BindOutput(o.c_str(), host);
    s.Run(Ort::RunOptions{nullptr}, b);
    const cudaError_t e = cudaDeviceSynchronize();
    if (e != cudaSuccess) throw std::runtime_error(std::string("cudaDeviceSynchronize failed: ") + cudaGetErrorString(e));
    return b.GetOutputValues();
}
#endif

}  // namespace zm::detect
