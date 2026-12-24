#pragma once

// The two models: one finds plates in a picture of a vehicle, one reads a plate.

#include "geometry.hpp"
#include "image_ops.hpp"

#include <memory>
#include <string>
#include <vector>

namespace zm::lpr {

struct FoundPlate {
    Box box;   // in the image passed in
    float score = 0;
};

struct PlateProbs {
    int slots = 0, classes = 0;
    std::vector<float> p;   // slots * classes, each slot sums to 1
};

struct PlateModels {
    virtual ~PlateModels() = default;
    // Both throw std::exception when the model fails to run.
    virtual std::vector<FoundPlate> find(const RgbImage& vehicle, float min_score) = 0;
    virtual PlateProbs read(const RgbImage& plate) = 0;
};

// `ep` is cpu, coreml or cuda; a provider that isn't there falls back to the CPU
// with a warning. Returns nullptr and sets `error` when a model can't be used.
std::unique_ptr<PlateModels> load_plate_models(const std::string& detector, const std::string& reader,
                                               const std::string& ep, std::string& error);

}  // namespace zm::lpr
