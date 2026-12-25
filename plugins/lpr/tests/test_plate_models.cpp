// Loading the plate finder and reader. Tests that need real models run only
// when ZM_LPR_MODELS names a folder with det.onnx and ocr.onnx.
#include "../plate_models.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <numeric>

using namespace zm::lpr;

namespace {
std::string model(const char* file) {
    const char* dir = std::getenv("ZM_LPR_MODELS");
    return dir && *dir ? (std::filesystem::path(dir) / file).string() : std::string();
}

RgbImage grey(int w, int h) {
    RgbImage img;
    img.w = w;
    img.h = h;
    img.px.assign(static_cast<size_t>(w) * h * 3, 128);
    return img;
}
}  // namespace

#define NEEDS_MODELS() \
    if (model("det.onnx").empty()) GTEST_SKIP() << "ZM_LPR_MODELS is not set"

TEST(PlateModels, MissingFileGivesError) {
    std::string error;
    EXPECT_EQ(load_plate_models("/no/such/finder.onnx", "/no/such/reader.onnx", "cpu", error), nullptr);
    EXPECT_NE(error.find("/no/such/finder.onnx"), std::string::npos) << error;
}

TEST(PlateModels, NotAModelGivesError) {
    const auto path = (std::filesystem::temp_directory_path() / "zm_lpr_not_a_model.onnx").string();
    std::ofstream(path) << "this is not a model\n";
    std::string error;
    EXPECT_EQ(load_plate_models(path, path, "cpu", error), nullptr);
    EXPECT_NE(error.find(path), std::string::npos) << error;
    std::filesystem::remove(path);
}

TEST(PlateModels, SwappedModelsGiveError) {
    NEEDS_MODELS();
    std::string error;
    EXPECT_EQ(load_plate_models(model("ocr.onnx"), model("ocr.onnx"), "cpu", error), nullptr);
    EXPECT_NE(error.find("ocr.onnx"), std::string::npos) << error;
    EXPECT_NE(error.find("[n,7]"), std::string::npos) << error;
    error.clear();
    EXPECT_EQ(load_plate_models(model("det.onnx"), model("det.onnx"), "cpu", error), nullptr);
    EXPECT_NE(error.find("det.onnx"), std::string::npos) << error;
    EXPECT_NE(error.find("[n,10,37]"), std::string::npos) << error;
}

TEST(PlateModels, ReadsPlainImage) {
    NEEDS_MODELS();
    std::string error;
    const auto models = load_plate_models(model("det.onnx"), model("ocr.onnx"), "cpu", error);
    ASSERT_NE(models, nullptr) << error;
    const auto read = models->read(grey(120, 40));
    ASSERT_EQ(read.slots, 10);
    ASSERT_EQ(read.classes, 37);
    ASSERT_EQ(read.p.size(), 370u);
    for (int s = 0; s < 10; ++s)
        EXPECT_NEAR(std::accumulate(read.p.begin() + s * 37, read.p.begin() + (s + 1) * 37, 0.f), 1, .01) << s;
    EXPECT_EQ(std::max_element(read.p.begin(), read.p.begin() + 37) - read.p.begin(), 36);   // padding
    EXPECT_TRUE(models->find(grey(300, 200), .3f).empty());
}

TEST(PlateModels, UnknownProviderUsesCpu) {
    NEEDS_MODELS();
    std::string error;
    EXPECT_NE(load_plate_models(model("det.onnx"), model("ocr.onnx"), "nonsense", error), nullptr) << error;
}
