// Every detector family from file to boxes on the ONNX Runtime CPU provider.
#include "detect_session.hpp"
#include "toy_detectors.hpp"

using namespace zm::detect;

namespace {

constexpr int kNet = 64;

struct Loaded {
    Ort::Env env{ORT_LOGGING_LEVEL_ERROR, "test"};
    Ort::Session session;
    explicit Loaded(const std::string& file)
        : session(env, std::string(TEST_DATA_DIR "/" + file).c_str(), Ort::SessionOptions{}) {}
};

std::vector<float> flat(float r, float g, float b) {
    std::vector<float> chw;
    for (const float v : {r, g, b}) chw.insert(chw.end(), kNet * kNet, v);
    return chw;
}

std::string load_error(const std::string& file, int net, const std::string& format) {
    Loaded m(file);
    try { identify(m.session, net, format); } catch (const std::runtime_error& e) { return e.what(); }
    return "";
}

}  // namespace

TEST(DetectSession, KnowsEachFamilyAndReadsItsBoxes) {
    const auto chw = flat(0.8f, 0.4f, 0.2f);
    for (const auto& toy : kToyDetectors) {
        Loaded m(toy.file);
        const DetectModel model = identify(m.session, kNet, "");
        EXPECT_STREQ(family_name(model.family), toy.family) << toy.file;
        std::vector<float> scratch;
        const auto boxes = run_on_host(m.session, model, chw.data(), compute_letterbox(kNet, kNet, kNet), 0.1f, {}, scratch);
        expect_boxes(boxes, toy.expect(0.8f, 0.4f, 0.2f), toy.file);
    }
}

TEST(DetectSession, NamingTheFormatGivesTheSameResult) {
    for (const auto& toy : kToyDetectors) {
        Loaded m(toy.file);
        EXPECT_STREQ(family_name(identify(m.session, kNet, toy.family).family), toy.family);
    }
}

TEST(DetectSession, YoloxImagenetTakesRgb) {
    Loaded m("toy_yolox.onnx");
    const DetectModel model = identify(m.session, kNet, "yolox_imagenet");
    // The toy's score is its first plane over 255: red, normalised, is far below 0.1.
    std::vector<float> scratch;
    const auto chw = flat(0.8f, 0.4f, 0.2f);
    const auto boxes = run_on_host(m.session, model, chw.data(), compute_letterbox(kNet, kNet, kNet), 0.001f, {}, scratch);
    ASSERT_EQ(boxes.size(), 1u);
    EXPECT_NEAR(boxes[0].confidence, (0.8f - 0.485f) / 0.229f / 255, 1e-5f);
}

TEST(DetectSession, SaysWhatIsWrongWithTheInputSize) {
    EXPECT_EQ(load_error("toy_rfdetr.onnx", 640, ""), "the model takes 64x64 pictures but input_size is 640");
}

TEST(DetectSession, SaysWhatTheModelHasWhenItIsNotTheFormatAskedFor) {
    const std::string e = load_error("mean_box.onnx", kNet, "d_fine");
    EXPECT_NE(e.find("model_format is d_fine but"), std::string::npos) << e;
    EXPECT_NE(e.find("output0 float[?,1,6]"), std::string::npos) << e;
}

// CoreML leaves a model with an open batch size to the processor.
TEST(DetectSession, OnePictureClosesTheBatchSize) {
    const auto chw = flat(0.8f, 0.4f, 0.2f);
    for (const auto& toy : kToyDetectors) {
        const std::string path = std::string(TEST_DATA_DIR "/") + toy.file;
        Ort::Env env{ORT_LOGGING_LEVEL_ERROR, "test"};
        Ort::SessionOptions so;
        one_picture_at_a_time(env, path.c_str(), so);
        Ort::Session s(env, path.c_str(), so);
        for (size_t k = 0; k < s.GetInputCount(); ++k)
            EXPECT_EQ(s.GetInputTypeInfo(k).GetTensorTypeAndShapeInfo().GetShape()[0], 1) << toy.file;
        const DetectModel model = identify(s, kNet, "");
        std::vector<float> scratch;
        expect_boxes(run_on_host(s, model, chw.data(), compute_letterbox(kNet, kNet, kNet), 0.1f, {}, scratch),
                     toy.expect(0.8f, 0.4f, 0.2f), toy.file);
    }
}

// A dark picture whose bottom right corner has the colours. The corner is a part of its
// own among 2 by 2, so its objects come from that look alone, moved to where they are.
TEST(DetectSession, EveryFamilyLooksAtPartsOfThePicture) {
    constexpr int kSide = 200, kPart = 125, kAt = kSide - kPart;   // tiles_of(): 5/8 of the side
    const float r = 0.8f, g = 0.4f, b = 0.6f;
    std::vector<uint8_t> rgb(static_cast<size_t>(3) * kSide * kSide);
    for (int y = kAt; y < kSide; ++y)
        for (int x = kAt; x < kSide; ++x) {
            uint8_t* px = rgb.data() + (static_cast<size_t>(y) * kSide + x) * 3;
            px[0] = static_cast<uint8_t>(r * 255), px[1] = static_cast<uint8_t>(g * 255), px[2] = static_cast<uint8_t>(b * 255);
        }
    for (const auto& toy : kToyDetectors) {
        Loaded m(toy.file);
        const DetectModel model = identify(m.session, kNet, "");
        auto want = toy.expect(r, g, b);
        const float least = 0.9f * std::min_element(want.begin(), want.end(), [](const Box& x, const Box& y) {
                                       return x.confidence < y.confidence; })->confidence;
        for (Box& w : want) {
            const float up = static_cast<float>(kPart) / kNet;
            w = {kAt + w.x * up, kAt + w.y * up, w.w * up, w.h * up, w.confidence, w.class_id};
        }
        std::vector<float> scratch, chw;
        std::vector<uint8_t> part;
        int looks = 0;
        const auto infer = [&](const float* in, const Letterbox& lb) -> std::optional<std::vector<Box>> {
            ++looks;
            return run_on_host(m.session, model, in, lb, least, {}, scratch);
        };
        const auto found = detect_tiled(rgb.data(), kSide, kSide, 2, kNet, part, chw, infer);
        EXPECT_EQ(looks, 5) << toy.file;
        EXPECT_TRUE(found.complete);
        expect_boxes(found.boxes, want, toy.file);
        EXPECT_TRUE(detect_tiled(rgb.data(), kSide, kSide, 1, kNet, part, chw, infer).boxes.empty())
            << toy.file << " does not see it in the whole picture";
    }
}

TEST(DetectSession, SaysWhenOnePartCouldNotBeLookedAt) {
    std::vector<uint8_t> rgb(static_cast<size_t>(3) * 100 * 100), part;
    std::vector<float> chw;
    int looks = 0;
    const auto infer = [&](const float*, const Letterbox&) -> std::optional<std::vector<Box>> {
        if (++looks == 3) return std::nullopt;
        return std::vector<Box>{};
    };
    EXPECT_FALSE(detect_tiled(rgb.data(), 100, 100, 2, kNet, part, chw, infer).complete);
    EXPECT_EQ(looks, 5) << "the other parts still count";
}
