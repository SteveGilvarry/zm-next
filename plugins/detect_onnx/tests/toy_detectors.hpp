#pragma once
// What the toy_*.onnx models (data/make_toy_detectors.py) must report for a 64x64
// picture of one colour, given as red, green and blue in 0..1.

#include "detect_postprocess.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <string>
#include <vector>

struct ToyDetector {
    const char* file;
    const char* family;
    std::vector<zm::detect::Box> (*expect)(float r, float g, float b);
};

inline float toy_sigmoid(float v) { return 1 / (1 + std::exp(-v)); }

inline const ToyDetector kToyDetectors[] = {
    {"toy_dfine.onnx", "d_fine", [](float r, float, float b) -> std::vector<zm::detect::Box> {
         return {{16, 16, 32, 32, r, 2}, {0, 0, 16, 32, b, 0}};
     }},
    {"toy_rfdetr.onnx", "rf_detr", [](float r, float, float) -> std::vector<zm::detect::Box> {
         return {{16, 24, 32, 16, toy_sigmoid((r - 0.485f) / 0.229f), 2}};
     }},
    {"toy_yolox.onnx", "yolox", [](float, float, float b) -> std::vector<zm::detect::Box> {
         return {{4, 8, 16, 24, b, 2}};
     }},
    {"mean_box.onnx", "nms_free", [](float r, float g, float b) -> std::vector<zm::detect::Box> {
         return {{0, 0, 10, 10, (r + g + b) / 3, 0}};
     }},
};

inline void expect_boxes(const std::vector<zm::detect::Box>& got, const std::vector<zm::detect::Box>& want, const std::string& what) {
    ASSERT_EQ(got.size(), want.size()) << what;
    for (size_t k = 0; k < got.size(); ++k) {
        EXPECT_NEAR(got[k].x, want[k].x, 0.01f) << what << " box " << k;
        EXPECT_NEAR(got[k].y, want[k].y, 0.01f) << what << " box " << k;
        EXPECT_NEAR(got[k].w, want[k].w, 0.01f) << what << " box " << k;
        EXPECT_NEAR(got[k].h, want[k].h, 0.01f) << what << " box " << k;
        EXPECT_NEAR(got[k].confidence, want[k].confidence, 0.015f) << what << " box " << k;
        EXPECT_EQ(got[k].class_id, want[k].class_id) << what << " box " << k;
    }
}
