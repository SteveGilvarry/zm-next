#pragma once
// detect_model.hpp - which kind of detector a model file holds, what it wants its
// input to look like, and how to read its output. Knows nothing of ONNX Runtime
// (detect_session.hpp connects the two), so tests need no model;
// tests/test_detect_model.cpp.

#include "detect_postprocess.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace zm::detect {

// A model input or output as the runtime reports it. A dimension of 0 or less is not fixed.
struct TensorDesc {
    enum class Type { Float, Int64, Other };
    std::string name;
    Type type = Type::Float;
    std::vector<int64_t> shape;
};

struct ModelDesc {
    std::vector<TensorDesc> inputs, outputs;
    std::string rfdetr;   // the "rfdetr_inference" metadata RF-DETR writes, or empty
};

// The preprocessing makes RGB in 0..1. This is what the model wants instead:
// out[c] = (in[c] - mean[c]) * gain[c], with c counted from blue when `bgr`.
struct InputNorm {
    bool bgr = false;
    float mean[3] = {0, 0, 0};
    float gain[3] = {1, 1, 1};
    bool identity() const {
        return !bgr && mean[0] == 0 && mean[1] == 0 && mean[2] == 0 && gain[0] == 1 && gain[1] == 1 && gain[2] == 1;
    }
};

struct DetectModel {
    enum class Family {
        NmsFree,   // YOLO26: one [N,6] output
        DFine,     // D-FINE, RT-DETR, DEIM: labels, boxes and scores, and the picture size as a second input
        RfDetr,    // RF-DETR: boxes in 0..1 and class logits
        Yolox,     // YOLOX: a grid of raw boxes, needs NMS
    };
    Family family = Family::NmsFree;
    int net = 640;
    int64_t batch = 0;                  // pictures per run; 0 = any number
    InputNorm norm;
    std::string image_input, size_input;  // size_input is empty unless the model has one
    std::vector<std::string> outputs;   // the ones to ask for, in the order decode_output() takes them
    std::vector<int> class_of;          // RfDetr: class id of each logit, -1 for none
};

// The names model_format takes, with "auto" first.
const std::vector<std::string>& model_formats();
const char* family_name(DetectModel::Family f);

// Works out the model, or takes `format`'s word for it. Throws std::runtime_error
// saying what is wrong when the model can't be used.
DetectModel identify_model(const ModelDesc& d, int net, const std::string& format);

// Fills `out` (3*net*net floats) with the picture as the model wants it.
void normalise(const InputNorm& norm, const float* chw, int net, float* out);

// One output tensor. Set `i` for an integer one, `f` for a float one.
struct OutputView {
    const float* f = nullptr;
    const int64_t* i = nullptr;
    std::vector<int64_t> shape;
};

// The objects in picture `item` of a batch, in source pixels. Throws when the
// tensors are not the shape the model promised.
std::vector<Box> decode_output(const DetectModel& m, const std::vector<OutputView>& out, int item, const Letterbox& lb,
                               float conf, const std::vector<int>& allow);

}  // namespace zm::detect
