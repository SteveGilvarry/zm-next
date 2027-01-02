// test_detect_onnx_plugin.cpp - the built plugin on the processor: pictures in,
// detection events out. toy_dfine.onnx always finds a car in the middle half of the
// picture and a person in the top left corner.
#include "../../common/tests/loaded_plugin.hpp"
#include "openvino_options.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <thread>

#if defined(__linux__)
#include <sys/resource.h>
#endif

using nlohmann::json;

namespace {

constexpr int kSide = 64;

struct Detector : LoadedPlugin {
    int analysed = 0;

    bool start(json cfg) {
        cfg["model_path"] = std::string(TEST_DATA_DIR) + "/toy_dfine.onnx";
        cfg["input_size"] = kSide;
        cfg["frame_width"] = cfg["frame_height"] = kSide;
        host.frame_analysed = [](void* h) { ++static_cast<Detector*>(static_cast<LoadedPlugin*>(h))->analysed; };
        return load("detect_onnx", cfg);
    }
    void picture(double seconds, uint32_t stream = 0) {
        std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + kSide * kSide * 3, 200);
        zm_frame_hdr_t h{};
        h.stream_id = stream;
        h.hw_type = ZM_FRAME_RGB24;
        h.bytes = kSide * kSide * 3;
        h.pts_usec = static_cast<uint64_t>(seconds * 1e6 + 0.5);
        std::memcpy(buf.data(), &h, sizeof(h));
        plugin.on_frame(&plugin, buf.data(), buf.size());
    }
    std::vector<json> detections() const {
        std::vector<json> out;
        for (const auto& e : published) if (e.value("type", "") == "detection") out.push_back(e);
        return out;
    }
};

// label -> its zones, in the only detection event there is
std::map<std::string, json> zones_by_label(const Detector& d) {
    std::map<std::string, json> out;
    const auto events = d.detections();
    EXPECT_EQ(events.size(), 1u) << d.log;
    for (const auto& e : events)
        for (const auto& o : e["detections"]) out[o["label"]] = o.value("zones", json());
    return out;
}

json zone(const char* name, const char* type, const char* units, double x1, double y1, double x2, double y2) {
    return {{"name", name}, {"type", type}, {"units", units}, {"points", {{x1, y1}, {x2, y1}, {x2, y2}, {x1, y2}}}};
}

}  // namespace

TEST(DetectOnnxPlugin, WithoutTheNewSettingsNothingChanges) {
    Detector d;
    ASSERT_TRUE(d.start(json::object())) << d.log;
    for (int i = 0; i < 50; ++i) d.picture(i);   // long enough for a parked car to count as one
    const auto events = d.detections();
    ASSERT_EQ(events.size(), 50u) << d.log;
    EXPECT_EQ(d.analysed, 50);
    EXPECT_EQ(d.warnings, 0) << d.log;
    std::set<std::string> keys;
    for (const auto& e : events) {
        ASSERT_EQ(e["detections"].size(), 2u);
        for (const auto& o : e["detections"]) for (const auto& [k, v] : o.items()) keys.insert(k);
    }
    EXPECT_EQ(keys, (std::set<std::string>{"bbox", "class_id", "confidence", "label"}));
}

TEST(DetectOnnxPlugin, OnlyWhatOverlapsAZoneCounts) {
    Detector d;
    ASSERT_TRUE(d.start({{"zones", json::array({zone("drive", "Active", "pixels", 40, 0, 64, 64), zone("lawn", "Active", "percent", 30, 80, 60, 100)})}}));
    d.picture(0);
    // The car reaches x 48 and stops at y 48; the lawn starts at 51.2.
    EXPECT_EQ(zones_by_label(d), (std::map<std::string, json>{{"car", json::array({"drive"})}}));
}

TEST(DetectOnnxPlugin, PercentIsOfTheWholePicture) {
    Detector d;
    ASSERT_TRUE(d.start({{"zones", json::array({zone("all", "Active", "percent", 0, 0, 100, 100)})}}));
    d.picture(0);
    EXPECT_EQ(zones_by_label(d), (std::map<std::string, json>{{"car", json::array({"all"})}, {"person", json::array({"all"})}}));
}

TEST(DetectOnnxPlugin, AnInactiveZoneDropsWhatIsCentredInIt) {
    Detector d;
    ASSERT_TRUE(d.start({{"zones", json::array({zone("path", "Inactive", "pixels", 0, 0, 20, 30)})}}));
    d.picture(0);
    EXPECT_EQ(zones_by_label(d), (std::map<std::string, json>{{"car", json::array()}}));
}

TEST(DetectOnnxPlugin, NothingInAZoneIsNoEvent) {
    Detector d;
    ASSERT_TRUE(d.start({{"zones", json::array({zone("gate", "Active", "pixels", 56, 56, 64, 64)})}}));
    d.picture(0);
    EXPECT_TRUE(d.detections().empty());
    EXPECT_EQ(d.analysed, 1);
    EXPECT_EQ(d.forwarded, 1u);
}

TEST(DetectOnnxPlugin, LooksNoFasterThanTheLimit) {
    Detector d;
    ASSERT_TRUE(d.start({{"max_fps", 2}}));
    for (int i = 0; i < 40; ++i) d.picture(i / 10.0);
    EXPECT_NEAR(d.analysed, 8, 1);
    EXPECT_EQ(d.detections().size(), static_cast<size_t>(d.analysed));   // the toy finds something each time it runs
    EXPECT_EQ(d.forwarded, 40u);
}

TEST(DetectOnnxPlugin, EachStreamHasItsOwnLimit) {
    Detector d;
    ASSERT_TRUE(d.start({{"max_fps", 1}}));
    for (int i = 0; i < 40; ++i) d.picture(i / 10.0, static_cast<uint32_t>(i % 2));
    std::map<int, int> looks;
    for (const auto& e : d.detections()) ++looks[e["stream_id"].get<int>()];
    EXPECT_NEAR(looks[0], 4, 1);
    EXPECT_NEAR(looks[1], 4, 1);
}

TEST(DetectOnnxPlugin, TheTrackerKeepsItsNumbersBehindTheLimit) {
    Detector d;
    LoadedPlugin tracker;
    ASSERT_TRUE(d.start({{"max_fps", 2}}));
    ASSERT_TRUE(tracker.load("tracker", json::object()));
    for (int i = 0; i < 200; ++i) d.picture(i / 10.0);
    for (const auto& e : d.detections()) tracker.send(e);
    std::map<std::string, std::set<int>> ids;
    for (const auto& e : tracker.published)
        for (const auto& o : e["detections"]) if (o["track_id"] != 0) ids[o["label"]].insert(o["track_id"].get<int>());
    EXPECT_EQ(ids["car"].size(), 1u);
    EXPECT_EQ(ids["person"].size(), 1u);
}

TEST(DetectOnnxPlugin, MarksWhatStaysPutWhenAsked) {
    Detector d;
    ASSERT_TRUE(d.start({{"still_after", 5}, {"max_fps", 2}}));
    for (int i = 0; i < 200; ++i) d.picture(i / 10.0);
    const auto events = d.detections();
    ASSERT_GE(events.size(), 30u);
    for (const auto& o : events.front()["detections"]) EXPECT_FALSE(o.contains("still"));
    for (const auto& o : events.back()["detections"]) EXPECT_TRUE(o.value("still", false)) << o;
}

// The toy finds the same two things in every picture, and they never move. Neither is a person.
TEST(DetectOnnxPlugin, WhatIsSeenTooFewTimesIsTentative) {
    Detector d;
    ASSERT_TRUE(d.start({{"confirm_looks", 3}, {"class_names", {"cat", "dog", "bird", "cow"}}}));
    for (int i = 0; i < 4; ++i) d.picture(i / 5.0);
    d.picture(1, 7);   // another camera starts from nothing
    const auto events = d.detections();
    ASSERT_EQ(events.size(), 5u) << d.log;   // the boxes go out at once
    for (size_t i = 0; i < events.size(); ++i) {
        EXPECT_EQ(events[i].value("look_again", false), i < 2 || i == 4) << i;
        for (const auto& o : events[i]["detections"]) EXPECT_EQ(o.value("tentative", false), true) << i << o;
    }
}

// A motion_gate with probe_interval passes one picture on now and then.
TEST(DetectOnnxPlugin, MarksWhatStaysPutInLooksFarApart) {
    Detector d;
    ASSERT_TRUE(d.start({{"still_after", 30}}));
    for (int i = 0; i < 10; ++i) d.picture(i * 5.0);
    const auto events = d.detections();
    ASSERT_EQ(events.size(), 10u);
    for (const auto& o : events[2]["detections"]) EXPECT_FALSE(o.contains("still"));
    for (const auto& o : events.back()["detections"]) EXPECT_TRUE(o.value("still", false)) << o;
}

#if defined(__linux__)
// How many of this process's threads have each nice value.
std::map<int, int> niceness() {
    std::map<int, int> out;
    for (const auto& task : std::filesystem::directory_iterator("/proc/self/task"))
        ++out[getpriority(PRIO_PROCESS, static_cast<id_t>(std::stoi(task.path().filename().string())))];
    return out;
}

TEST(DetectOnnxPlugin, LowPriorityCoversTheModelsOwnThreads) {
    const int normal = getpriority(PRIO_PROCESS, 0);
    if (normal >= 19) GTEST_SKIP() << "the test itself runs at the lowest priority";
    for (const bool low : {false, true}) {
        Detector d;
        ASSERT_TRUE(d.start({{"threads", 3}, {"low_priority", low}}));   // two threads besides the caller's
        const std::map<int, int> want = low ? std::map<int, int>{{normal, 1}, {19, 3}} : std::map<int, int>{{normal, 4}};
        std::map<int, int> seen;
        std::thread([&] {   // stands in for the stage's own thread
            d.picture(0);
            // The kernel lists a thread that has ended for a moment longer.
            for (int i = 0; i < 200 && (seen = niceness()) != want; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }).join();
        EXPECT_EQ(seen, want);
        EXPECT_EQ(d.detections().size(), 1u);
        EXPECT_EQ(getpriority(PRIO_PROCESS, 0), normal);
    }
}
#endif

TEST(OpenVinoOptions, ThreadsLimitTheProcessorOnly) {
    const auto cpu = zm::detect::openvino_options("CPU", 2);
    EXPECT_EQ(cpu.at("device_type"), "CPU");
    EXPECT_EQ(json::parse(cpu.at("load_config")),
              (json{{"CPU", {{"INFERENCE_NUM_THREADS", "2"}, {"ENABLE_CPU_PINNING", false}}}}));
    EXPECT_EQ(zm::detect::openvino_options("GPU", 2).size(), 1u);
    EXPECT_EQ(zm::detect::openvino_options("CPU", 0).size(), 1u);   // as before: OpenVINO chooses
}
