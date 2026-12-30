// Telling the detector families apart, and what each makes of its output. The shapes
// are those of the published exports.
#include "detect_model.hpp"

#include <gtest/gtest.h>

#include <cmath>

using namespace zm::detect;
using Type = TensorDesc::Type;
using Family = DetectModel::Family;

namespace {

ModelDesc yolo26() { return {{{"images", Type::Float, {0, 3, 0, 0}}}, {{"output0", Type::Float, {1, 300, 6}}}, ""}; }
ModelDesc dfine() {
    return {{{"images", Type::Float, {0, 3, 640, 640}}, {"orig_target_sizes", Type::Int64, {0, 2}}},
            {{"labels", Type::Int64, {0, 300}}, {"boxes", Type::Float, {0, 300, 4}}, {"scores", Type::Float, {0, 300}}},
            ""};
}
ModelDesc rfdetr() {
    return {{{"input", Type::Float, {0, 3, 384, 384}}},
            {{"dets", Type::Float, {0, 300, 4}}, {"labels", Type::Float, {0, 300, 91}}},
            ""};
}
ModelDesc yolox() { return {{{"images", Type::Float, {1, 3, 416, 416}}}, {{"output", Type::Float, {1, 3549, 85}}}, ""}; }

std::string error(const ModelDesc& d, int net, const std::string& format = "") {
    try { identify_model(d, net, format); } catch (const std::runtime_error& e) { return e.what(); }
    return "";
}

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

}  // namespace

TEST(IdentifyModel, TellsTheFamiliesApart) {
    EXPECT_EQ(identify_model(yolo26(), 640, "").family, Family::NmsFree);
    EXPECT_EQ(identify_model(dfine(), 640, "auto").family, Family::DFine);
    EXPECT_EQ(identify_model(rfdetr(), 384, "").family, Family::RfDetr);
    EXPECT_EQ(identify_model(yolox(), 416, "").family, Family::Yolox);
}

TEST(IdentifyModel, OneClassYoloxIsNotTakenForNmsFree) {
    ModelDesc d = yolox();
    d.outputs[0].shape = {1, 3549, 6};
    EXPECT_EQ(identify_model(d, 416, "").family, Family::Yolox);
    EXPECT_EQ(identify_model(d, 416, "nms_free").family, Family::NmsFree);
}

TEST(IdentifyModel, KnowsWhatEachWantsAsInput) {
    EXPECT_TRUE(identify_model(yolo26(), 640, "").norm.identity());
    EXPECT_TRUE(identify_model(dfine(), 640, "").norm.identity());
    EXPECT_EQ(identify_model(dfine(), 640, "").size_input, "orig_target_sizes");
    const InputNorm r = identify_model(rfdetr(), 384, "").norm;
    EXPECT_FALSE(r.bgr);
    EXPECT_FLOAT_EQ(r.mean[0], 0.485f);
    EXPECT_FLOAT_EQ(r.gain[2], 1 / 0.225f);
    const InputNorm x = identify_model(yolox(), 416, "").norm;
    EXPECT_TRUE(x.bgr);
    EXPECT_FLOAT_EQ(x.gain[0], 255);
    EXPECT_FALSE(identify_model(yolox(), 416, "yolox_imagenet").norm.bgr);
}

TEST(IdentifyModel, OutputOrderDoesNotMatter) {
    ModelDesc d = dfine();
    std::swap(d.outputs[0], d.outputs[2]);
    EXPECT_EQ(identify_model(d, 640, "").outputs, (std::vector<std::string>{"labels", "boxes", "scores"}));
}

TEST(IdentifyModel, TakesTheBatchSizeFromTheFile) {
    EXPECT_EQ(identify_model(dfine(), 640, "").batch, 0);
    EXPECT_EQ(identify_model(yolox(), 416, "").batch, 1);
}

// COCO numbers its 80 classes 1 to 90; the rest of zm-next counts 0 to 79.
TEST(IdentifyModel, RenumbersRfDetrsCocoClasses) {
    const auto of = identify_model(rfdetr(), 384, "").class_of;
    ASSERT_EQ(of.size(), 91u);
    EXPECT_EQ(of[0], -1);
    EXPECT_EQ(of[1], 0);    // person
    EXPECT_EQ(of[3], 2);    // car
    EXPECT_EQ(of[8], 7);    // truck
    EXPECT_EQ(of[12], -1);  // never used
    EXPECT_EQ(of[13], 11);  // stop sign
    EXPECT_EQ(of[18], 16);  // dog
    EXPECT_EQ(of[90], 79);  // toothbrush
}

TEST(IdentifyModel, UsesRfDetrsOwnMetadata) {
    ModelDesc d = rfdetr();
    d.outputs[1].shape = {0, 300, 4};
    d.rfdetr = R"({"class_id_to_name":{"0":"parcel","2":"bin"},"means":[0.5,0.5,0.5],"stds":[0.25,0.25,0.25]})";
    const DetectModel m = identify_model(d, 384, "");
    EXPECT_EQ(m.class_of, (std::vector<int>{0, -1, 1, -1}));
    EXPECT_FLOAT_EQ(m.norm.mean[1], 0.5f);
    EXPECT_FLOAT_EQ(m.norm.gain[1], 4);
}

TEST(IdentifyModel, SaysWhyItCannotUseAModel) {
    ModelDesc raw = yolo26();
    raw.outputs[0].shape = {1, 84, 8400};   // YOLO without its end-to-end head
    EXPECT_TRUE(has(error(raw, 640), "cannot tell how to read this model")) << error(raw, 640);
    EXPECT_TRUE(has(error(raw, 640), "output0 float[1,84,8400]")) << error(raw, 640);
    EXPECT_TRUE(has(error(raw, 640), "set model_format")) << error(raw, 640);
    EXPECT_TRUE(has(error(raw, 640, "yolov9"), "unknown model_format 'yolov9'; use one of auto, nms_free")) << error(raw, 640, "yolov9");
    EXPECT_EQ(error(rfdetr(), 640), "the model takes 384x384 pictures but input_size is 640");
    ModelDesc text = yolo26();
    text.inputs[0] = {"tokens", Type::Int64, {1, 77}};
    EXPECT_TRUE(has(error(text, 640), "does not take a float picture")) << error(text, 640);
}

TEST(Normalise, SwapsPlanesAndScales) {
    const float in[12] = {0.1f, 0.1f, 0.1f, 0.1f, 0.2f, 0.2f, 0.2f, 0.2f, 0.3f, 0.3f, 0.3f, 0.3f};
    float out[12];
    InputNorm n;
    n.bgr = true;
    n.mean[0] = 0.1f;
    n.gain[0] = 10;
    n.gain[1] = n.gain[2] = 255;
    normalise(n, in, 2, out);
    EXPECT_FLOAT_EQ(out[0], 2);       // blue
    EXPECT_FLOAT_EQ(out[4], 51);      // green
    EXPECT_FLOAT_EQ(out[11], 25.5f);  // red
}

// A 1280x720 picture in 640x640: scale 0.5, 140 rows of padding above.
TEST(DecodeOutput, DFineReadsTheRightPictureAndUndoesTheLetterbox) {
    const DetectModel m = identify_model(dfine(), 640, "");
    const std::vector<int64_t> labels{0, 0, 2, 0};
    std::vector<float> boxes(16, 0);
    const float car[4] = {100, 240, 200, 340};
    std::copy(car, car + 4, boxes.begin() + 8);
    const std::vector<float> scores{0, 0, 0.9f, 0.3f};
    const std::vector<OutputView> out{{nullptr, labels.data(), {2, 2}}, {boxes.data(), nullptr, {2, 2, 4}}, {scores.data(), nullptr, {2, 2}}};
    const Letterbox lb = compute_letterbox(1280, 720, 640);
    EXPECT_TRUE(decode_output(m, out, 0, lb, 0.5f, {}).empty());
    const auto got = decode_output(m, out, 1, lb, 0.5f, {});
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].class_id, 2);
    EXPECT_NEAR(got[0].x, 200, 0.01f);
    EXPECT_NEAR(got[0].y, 200, 0.01f);
    EXPECT_NEAR(got[0].w, 200, 0.01f);
    EXPECT_NEAR(got[0].h, 200, 0.01f);
    EXPECT_TRUE(decode_output(m, out, 1, lb, 0.5f, {0}).empty());   // class_filter
}

// The class filter works on zm-next's class numbers, not on RF-DETR's.
TEST(DecodeOutput, RfDetrFiltersOnRenumberedClasses) {
    const DetectModel m = identify_model(rfdetr(), 384, "");
    const std::vector<float> dets{0.5f, 0.5f, 0.25f, 0.5f};
    std::vector<float> logits(91, -10);
    logits[3] = 2;
    logits[1] = 1;
    const std::vector<OutputView> out{{dets.data(), nullptr, {1, 1, 4}}, {logits.data(), nullptr, {1, 1, 91}}};
    const Letterbox lb = compute_letterbox(384, 384, 384);
    const auto got = decode_output(m, out, 0, lb, 0.25f, {2});
    ASSERT_EQ(got.size(), 1u);   // no more boxes than queries
    EXPECT_EQ(got[0].class_id, 2);
    EXPECT_NEAR(got[0].confidence, 1 / (1 + std::exp(-2.f)), 1e-5f);
    EXPECT_NEAR(got[0].x, 144, 0.01f);
    EXPECT_NEAR(got[0].w, 96, 0.01f);
    EXPECT_NEAR(got[0].h, 192, 0.01f);
}

// A YOLOX file exported with --decode_in_inference already has its boxes in pixels.
TEST(DecodeOutput, YoloxReadsBothExports) {
    ModelDesc d = yolox();
    d.inputs[0].shape = {1, 3, 64, 64};
    d.outputs[0].shape = {1, 84, 85};
    const DetectModel m = identify_model(d, 64, "");
    const Letterbox lb = compute_letterbox(64, 64, 64);
    for (const bool pixels : {false, true}) {
        std::vector<float> rows(84 * 85, 0);
        int i = 0;
        for (const int stride : {8, 16, 32})
            for (int gy = 0; gy < 64 / stride; ++gy)
                for (int gx = 0; gx < 64 / stride; ++gx, ++i) {
                    float* r = &rows[static_cast<size_t>(i) * 85];
                    r[0] = pixels ? (static_cast<float>(gx) + 0.5f) * static_cast<float>(stride) : 0.5f;
                    r[1] = pixels ? (static_cast<float>(gy) + 0.5f) * static_cast<float>(stride) : 0.5f;
                    r[2] = r[3] = pixels ? static_cast<float>(stride) : 0;
                }
        rows[85 * 82 + 4] = 0.8f;          // the 32 pixel cell at x 0, y 1
        rows[85 * 82 + 5 + 16] = 0.5f;     // dog
        const auto got = decode_output(m, {{rows.data(), nullptr, {1, 84, 85}}}, 0, lb, 0.25f, {});
        ASSERT_EQ(got.size(), 1u) << pixels;
        EXPECT_EQ(got[0].class_id, 16);
        EXPECT_NEAR(got[0].confidence, 0.4f, 1e-5f);
        EXPECT_NEAR(got[0].x, 0, 0.01f);
        EXPECT_NEAR(got[0].y, 32, 0.01f);
        EXPECT_NEAR(got[0].w, 32, 0.01f);
    }
}

TEST(DecodeOutput, RefusesAnOutputOfTheWrongShape) {
    const DetectModel m = identify_model(rfdetr(), 384, "");
    const std::vector<float> f(400, 0);
    const std::vector<OutputView> out{{f.data(), nullptr, {1, 4, 4}}, {f.data(), nullptr, {1, 4, 80}}};
    const Letterbox lb = compute_letterbox(384, 384, 384);
    EXPECT_THROW(decode_output(m, out, 0, lb, 0.25f, {}), std::runtime_error);
    EXPECT_THROW(decode_output(m, {}, 0, lb, 0.25f, {}), std::runtime_error);
}
