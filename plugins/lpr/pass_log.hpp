#pragma once

// Keeps a record of passes on disk: one JSON line per pass in a file per day,
// with a picture of the plate and one of the vehicle, for a set number of days.
//
//   <dir>/2026-12-25.jsonl
//   <dir>/2026-12-25/140321-0-7-plate.jpg     time, stream, visit
//   <dir>/2026-12-25/140321-0-7-car.jpg
//
// Not thread safe.

#include "image_ops.hpp"

#include <nlohmann/json.hpp>

#include <ctime>
#include <functional>
#include <string>

namespace zm::lpr {

class PassLog {
public:
    // keep_days 0 keeps everything. `now` is for tests.
    PassLog(std::string dir, int keep_days, std::function<std::time_t()> now = {});

    // Adds "time" and the relative paths "plate_picture" and "car_picture" to
    // `pass` and appends it. An empty image is left out. False, with `error`
    // set, when any part of it failed; whatever could be kept is kept.
    bool write(nlohmann::json& pass, const RgbImage& plate, const RgbImage& car, std::string& error);

    // Deletes days older than keep_days and returns how many. Only files this
    // class makes are touched. write() runs it once per day.
    int prune(std::string& error);

private:
    std::string dir_;
    int keep_days_;
    std::function<std::time_t()> now_;
    std::string pruned_on_;
};

}  // namespace zm::lpr
