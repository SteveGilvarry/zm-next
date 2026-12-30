// test_detect_seg_plugin.cpp - the built plugin on the processor. toy_seg.onnx always
// finds class 0 in the left half of the picture and class 1 in the right.
#include "../../common/tests/loaded_plugin.hpp"

#include <gtest/gtest.h>

#include <cstring>

using nlohmann::json;

namespace {

constexpr int kSide = 64;

// The one event for one picture; null when there is none.
json event(json cfg) {
    LoadedPlugin p;
    cfg["model_path"] = std::string(TEST_DATA_DIR) + "/toy_seg.onnx";
    cfg["input_size"] = kSide;
    cfg["frame_width"] = cfg["frame_height"] = kSide;
    cfg["event_type"] = "detection";   // what the tracker reads
    cfg["class_names"] = {"left", "right"};
    EXPECT_TRUE(p.load("detect_seg", cfg)) << p.log;
    std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + kSide * kSide * 3, 200);
    zm_frame_hdr_t h{};
    h.hw_type = ZM_FRAME_RGB24;
    h.bytes = kSide * kSide * 3;
    std::memcpy(buf.data(), &h, sizeof(h));
    p.plugin.on_frame(&p.plugin, buf.data(), buf.size());
    EXPECT_EQ(p.forwarded, 1u);
    EXPECT_LE(p.published.size(), 1u);
    return p.published.empty() ? json() : p.published[0];
}

json objects(const json& cfg) {
    const json e = event(cfg);
    return e.is_null() ? e : e["detections"];
}

json zones(const char* name, const char* units, const json& points) {
    return {{"zones", json::array({{{"name", name}, {"type", "Active"}, {"units", units}, {"points", points}}})}};
}

}  // namespace

TEST(DetectSegPlugin, WithoutZonesBothCount) {
    const auto got = objects(json::object());
    ASSERT_EQ(got.size(), 2u) << got;
    for (const auto& o : got) {
        EXPECT_FALSE(o.contains("zones"));
        EXPECT_GE(o["polygon"].size(), 3u);
    }
}

TEST(DetectSegPlugin, OnlyWhatOverlapsAZoneCounts) {
    const auto got = objects(zones("gate", "percent", {{60, 0}, {100, 0}, {100, 100}, {60, 100}}));
    ASSERT_EQ(got.size(), 1u) << got;
    EXPECT_EQ(got[0]["label"], "right");
    EXPECT_EQ(got[0]["zones"], json::array({"gate"}));
    EXPECT_GE(got[0]["polygon"].size(), 3u);
}

TEST(DetectSegPlugin, NothingInAZoneIsNoEvent) {
    EXPECT_TRUE(objects(zones("sky", "pixels", {{0, 0}, {64, 0}, {64, 4}, {0, 4}})).is_null());
}

TEST(DetectSegPlugin, WhatIsSeenOnceIsTentative) {
    const auto one = event({{"confirm_looks", 2}});
    EXPECT_EQ(one["look_again"], true) << one;
    for (const auto& o : one["detections"]) EXPECT_EQ(o["tentative"], true) << o;
    const auto today = event(json::object());
    EXPECT_FALSE(today.contains("look_again")) << today;
    for (const auto& o : today["detections"]) EXPECT_FALSE(o.contains("tentative")) << o;
}
