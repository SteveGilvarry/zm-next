#include "detect_model.hpp"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <map>
#include <stdexcept>

namespace zm::detect {

namespace {

using Type = TensorDesc::Type;
using Family = DetectModel::Family;

// COCO numbers its 80 classes 1 to 90 with gaps. RF-DETR's logits use those
// numbers; everything else here counts 0 to 79.
constexpr int kCocoGaps[] = {0, 12, 26, 29, 30, 45, 66, 68, 69, 71, 83};
constexpr int kCocoSlots = 91;

constexpr InputNorm kImageNet{false, {0.485f, 0.456f, 0.406f}, {1 / 0.229f, 1 / 0.224f, 1 / 0.225f}};
constexpr InputNorm kBgr255{true, {0, 0, 0}, {255, 255, 255}};

std::string describe(const std::vector<TensorDesc>& tensors) {
    std::string s;
    for (const auto& t : tensors) {
        s += (s.empty() ? "" : ", ") + t.name;
        s += t.type == Type::Float ? " float[" : t.type == Type::Int64 ? " int64[" : " other[";
        for (size_t k = 0; k < t.shape.size(); ++k)
            s += (k ? "," : "") + (t.shape[k] > 0 ? std::to_string(t.shape[k]) : std::string("?"));
        s += "]";
    }
    return s.empty() ? "none" : s;
}

bool is(const TensorDesc& t, Type type, size_t rank) { return t.type == type && t.shape.size() == rank; }

const TensorDesc* named(const std::vector<TensorDesc>& tensors, const std::string& name) {
    for (const auto& t : tensors)
        if (t.name == name) return &t;
    return nullptr;
}

bool as_nms_free(const ModelDesc& d, DetectModel& m) {
    if (d.outputs.empty()) return false;
    const auto& o = d.outputs.front();
    if (o.type != Type::Float || (o.shape.size() != 2 && o.shape.size() != 3) || o.shape.back() != 6) return false;
    m.outputs = {o.name};
    return true;
}

bool as_dfine(const ModelDesc& d, DetectModel& m) {
    const TensorDesc *size = nullptr, *labels = nullptr, *boxes = nullptr, *scores = nullptr;
    for (const auto& t : d.inputs)
        if (is(t, Type::Int64, 2)) size = &t;
    for (const auto& t : d.outputs) {
        if (is(t, Type::Int64, 2)) labels = &t;
        else if (is(t, Type::Float, 3) && t.shape[2] == 4) boxes = &t;
        else if (is(t, Type::Float, 2)) scores = &t;
    }
    if (!size || !labels || !boxes || !scores) return false;
    m.size_input = size->name;
    m.outputs = {labels->name, boxes->name, scores->name};
    return true;
}

// The class of each logit. RF-DETR's metadata names them; without it, 91 of them
// are COCO's numbers, and otherwise the last one stands for "nothing".
std::vector<int> rfdetr_classes(const nlohmann::json& meta, int64_t slots) {
    std::vector<int> of(static_cast<size_t>(slots), -1);
    if (const auto names = meta.find("class_id_to_name"); names != meta.end() && names->is_object() && !names->empty()) {
        std::map<int, int> ids;   // in order
        for (const auto& [id, name] : names->items()) ids[std::atoi(id.c_str())] = 0;
        int next = 0;
        for (const auto& [id, unused] : ids)
            if (id >= 0 && id < slots) of[static_cast<size_t>(id)] = next++;
        return of;
    }
    if (slots == kCocoSlots) {
        int next = 0;
        for (int s = 0; s < kCocoSlots; ++s)
            if (std::find(std::begin(kCocoGaps), std::end(kCocoGaps), s) == std::end(kCocoGaps))
                of[static_cast<size_t>(s)] = next++;
        return of;
    }
    for (int s = 0; s + 1 < slots; ++s) of[static_cast<size_t>(s)] = s;
    return of;
}

bool as_rfdetr(const ModelDesc& d, bool by_shape, DetectModel& m) {
    const TensorDesc *boxes = named(d.outputs, "dets"), *logits = named(d.outputs, "labels");
    if (by_shape && (!boxes || !logits)) {
        boxes = logits = nullptr;
        for (const auto& t : d.outputs) {
            if (!is(t, Type::Float, 3)) continue;
            if (!boxes && t.shape[2] == 4) boxes = &t;
            else if (!logits) logits = &t;
        }
    }
    if (!boxes || !logits || !is(*boxes, Type::Float, 3) || !is(*logits, Type::Float, 3) || boxes->shape[2] != 4 ||
        logits->shape[2] < 1)
        return false;
    m.outputs = {boxes->name, logits->name};
    m.norm = kImageNet;
    const auto meta = nlohmann::json::parse(d.rfdetr, nullptr, false);
    m.class_of = rfdetr_classes(meta.is_object() ? meta : nlohmann::json::object(), logits->shape[2]);
    if (meta.is_object()) {
        const auto means = meta.value("means", std::vector<float>()), stds = meta.value("stds", std::vector<float>());
        for (size_t c = 0; means.size() == 3 && stds.size() == 3 && c < 3; ++c) {
            m.norm.mean[c] = means[c];
            m.norm.gain[c] = 1 / stds[c];
        }
    }
    return true;
}

bool as_yolox(const ModelDesc& d, DetectModel& m) {
    if (d.outputs.size() != 1) return false;
    const auto& o = d.outputs.front();
    if (!is(o, Type::Float, 3) || o.shape[1] != grid_cells(m.net) || o.shape[2] < 6) return false;
    m.outputs = {o.name};
    m.norm = kBgr255;
    return true;
}

}  // namespace

const std::vector<std::string>& model_formats() {
    static const std::vector<std::string> names{"auto", "nms_free", "d_fine", "rf_detr", "yolox", "yolox_imagenet"};
    return names;
}

const char* family_name(Family f) {
    switch (f) {
        case Family::NmsFree: return "nms_free";
        case Family::DFine: return "d_fine";
        case Family::RfDetr: return "rf_detr";
        case Family::Yolox: return "yolox";
    }
    return "?";
}

DetectModel identify_model(const ModelDesc& d, int net, const std::string& format) {
    const auto& known = model_formats();
    if (!format.empty() && std::find(known.begin(), known.end(), format) == known.end()) {
        std::string names;
        for (const auto& n : known) names += (names.empty() ? "" : ", ") + n;
        throw std::runtime_error("unknown model_format '" + format + "'; use one of " + names);
    }
    const bool automatic = format.empty() || format == "auto";
    const std::string found = "inputs: " + describe(d.inputs) + "; outputs: " + describe(d.outputs);

    DetectModel m;
    m.net = net;
    const TensorDesc* image = nullptr;
    for (const auto& t : d.inputs)
        if (!image && t.shape.size() == 4) image = &t;
    if (!image || image->type != Type::Float || (image->shape[1] > 0 && image->shape[1] != 3))
        throw std::runtime_error("the model does not take a float picture of 3 planes (" + found + ")");
    const int64_t h = image->shape[2], w = image->shape[3];
    if ((h > 0 && h != net) || (w > 0 && w != net))
        throw std::runtime_error("the model takes " + std::to_string(w) + "x" + std::to_string(h) +
                                 " pictures but input_size is " + std::to_string(net));
    m.image_input = image->name;
    m.batch = std::max<int64_t>(0, image->shape[0]);

    // YOLOX before NMS-free: with one class its rows are 6 wide too.
    if (automatic ? as_dfine(d, m) : format == "d_fine" && as_dfine(d, m)) m.family = Family::DFine;
    else if (automatic ? as_rfdetr(d, false, m) : format == "rf_detr" && as_rfdetr(d, true, m)) m.family = Family::RfDetr;
    else if (automatic ? as_yolox(d, m) : format.rfind("yolox", 0) == 0 && as_yolox(d, m)) m.family = Family::Yolox;
    else if ((automatic || format == "nms_free") && as_nms_free(d, m)) m.family = Family::NmsFree;
    else if (automatic)
        throw std::runtime_error("cannot tell how to read this model (" + found +
                                 "). It can be YOLO26 exported with its end-to-end head, D-FINE, RF-DETR or YOLOX; "
                                 "set model_format if it is one of these");
    else throw std::runtime_error("model_format is " + format + " but the model does not look like one (" + found + ")");

    if (format == "yolox_imagenet") m.norm = kImageNet;
    return m;
}

void normalise(const InputNorm& norm, const float* chw, int net, float* out) {
    const size_t plane = static_cast<size_t>(net) * net;
    for (size_t c = 0; c < 3; ++c) {
        const float* from = chw + (norm.bgr ? 2 - c : c) * plane;
        float* to = out + c * plane;
        const float mean = norm.mean[c], gain = norm.gain[c];
        for (size_t k = 0; k < plane; ++k) to[k] = (from[k] - mean) * gain;
    }
}

std::vector<Box> decode_output(const DetectModel& m, const std::vector<OutputView>& out, int item, const Letterbox& lb,
                               float conf, const std::vector<int>& allow) {
    // Row `item` of output `k`, after checking it is there and as wide as expected.
    const auto shaped = [&](size_t k, size_t rank, int64_t last) {
        return k < out.size() && (out[k].f || out[k].i) && out[k].shape.size() == rank && out[k].shape[0] > item &&
               (last <= 0 || out[k].shape[rank - 1] == last);
    };
    const auto bad = [&]() {
        std::string s;
        for (const auto& o : out) {
            s += s.empty() ? "[" : " [";
            for (size_t k = 0; k < o.shape.size(); ++k) s += (k ? "," : "") + std::to_string(o.shape[k]);
            s += "]";
        }
        return std::runtime_error(std::string("the model's output is not what a ") + family_name(m.family) +
                                  " model gives: " + s);
    };
    switch (m.family) {
        case Family::NmsFree: {
            if (item == 0 && shaped(0, 2, 6) && out[0].f)
                return decode_nms_free(out[0].f, static_cast<int>(out[0].shape[0]), lb, conf, allow);
            if (!shaped(0, 3, 6) || !out[0].f) throw bad();
            const int64_t n = out[0].shape[1];
            return decode_nms_free(out[0].f + item * n * 6, static_cast<int>(n), lb, conf, allow);
        }
        case Family::DFine: {
            if (!shaped(0, 2, 0) || !out[0].i || !shaped(1, 3, 4) || !out[1].f || !shaped(2, 2, 0) || !out[2].f) throw bad();
            const int64_t n = out[0].shape[1];
            if (out[1].shape[1] != n || out[2].shape[1] != n) throw bad();
            return decode_labelled(out[0].i + item * n, out[1].f + item * n * 4, out[2].f + item * n,
                                   static_cast<int>(n), lb, conf, allow);
        }
        case Family::RfDetr: {
            const auto slots = static_cast<int64_t>(m.class_of.size());
            if (!shaped(0, 3, 4) || !out[0].f || !shaped(1, 3, slots) || !out[1].f) throw bad();
            const int64_t n = out[0].shape[1];
            if (out[1].shape[1] != n) throw bad();
            return decode_logits(out[0].f + item * n * 4, out[1].f + item * n * slots, static_cast<int>(n),
                                 static_cast<int>(slots), m.class_of, lb, conf, allow);
        }
        case Family::Yolox: {
            if (!shaped(0, 3, 0) || !out[0].f || out[0].shape[1] != grid_cells(m.net) || out[0].shape[2] < 6) throw bad();
            const int64_t columns = out[0].shape[2];
            return decode_grid(out[0].f + item * out[0].shape[1] * columns, m.net, static_cast<int>(columns), lb, conf, allow);
        }
    }
    throw bad();
}

}  // namespace zm::detect
