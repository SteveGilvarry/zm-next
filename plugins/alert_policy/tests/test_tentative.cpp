// test_tentative.cpp - an object the detector isn't sure of yet raises no alert and
// no rule, and nothing is lost once it is.
#include "../../common/tests/loaded_plugin.hpp"

#include <gtest/gtest.h>

#include <chrono>

using nlohmann::json;

namespace {

// Someone at x, in the `n`th look, five a second.
json look(const char* type, int n, double x, bool tentative, int track = 1) {
    json o = {{"label", "person"}, {"confidence", 0.6}, {"class_id", 0}, {"bbox", {x, 100, 40, 100}}};
    if (track) o["track_id"] = track;
    if (tentative) o["tentative"] = true;
    return {{"type", type}, {"stream_id", 0}, {"pts_usec", 200000 * n}, {"detections", json::array({o})}};
}

}  // namespace

TEST(Tentative, TheTrackerKeepsTheMarkAndTheTrack) {
    LoadedPlugin tracker;
    ASSERT_TRUE(tracker.load("tracker", json::object()));
    for (int n = 0; n < 6; ++n) tracker.send(look("detection", n, 100 + 5 * n, n < 4, 0));
    ASSERT_EQ(tracker.published.size(), 6u);
    for (int n = 0; n < 6; ++n) EXPECT_EQ(tracker.published[n]["detections"][0].value("tentative", false), n < 4) << n;
    EXPECT_GT(tracker.published[3]["detections"][0]["track_id"], 0);
    EXPECT_EQ(tracker.published[3]["detections"][0]["track_id"], tracker.published[5]["detections"][0]["track_id"]);
}

TEST(Tentative, TheAlertComesWhenItIsSure) {
    LoadedPlugin policy;
    ASSERT_TRUE(policy.load("alert_policy", json::object()));
    for (int n = 0; n < 4; ++n) policy.send(look("tracked_detection", n, 100, true));
    EXPECT_TRUE(policy.published.empty());
    for (int n = 4; n < 8; ++n) policy.send(look("tracked_detection", n, 100, false));
    ASSERT_EQ(policy.published.size(), 1u);
    EXPECT_EQ(policy.published[0]["reason"], "new");
    EXPECT_EQ(policy.published[0]["pts_usec"], 800000);
}

TEST(Tentative, ALineCrossedMeanwhileStillCounts) {
    LoadedPlugin rules;
    const json line = {{"name", "gate"}, {"type", "linecross"}, {"line", {{200, 0}, {200, 400}}}};
    ASSERT_TRUE(rules.load("analytics_rules", {{"rules", json::array({line})}}));
    rules.send(look("tracked_detection", 0, 100, true));
    rules.send(look("tracked_detection", 1, 250, true));   // past it
    EXPECT_TRUE(rules.published.empty());
    rules.send(look("tracked_detection", 2, 300, false));
    ASSERT_EQ(rules.published.size(), 1u) << rules.log;
    EXPECT_EQ(rules.published[0]["rule"], "gate");
    rules.send(look("tracked_detection", 3, 350, false));
    EXPECT_EQ(rules.published.size(), 1u);
}

// Nor for a parked car.
TEST(Tentative, NoSnapshotOfWhatDoesntCount) {
    const auto root = std::filesystem::temp_directory_path() / ("zm_snap_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    LoadedPlugin snap;
    ASSERT_TRUE(snap.load("store_snapshot", {{"root", root.string()}, {"allow_unmasked", true}, {"frame_width", 32}, {"frame_height", 32}}));
    std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + 32 * 32 * 3, 90);
    zm_frame_hdr_t h{};
    h.hw_type = ZM_FRAME_RGB24;
    h.bytes = 32 * 32 * 3;
    std::memcpy(buf.data(), &h, sizeof(h));
    snap.plugin.on_frame(&snap.plugin, buf.data(), buf.size());
    snap.send(look("detection", 0, 100, true));
    json parked = look("detection", 1, 100, false);
    parked["detections"][0]["still"] = true;
    snap.send(parked);
    EXPECT_TRUE(snap.published.empty()) << snap.published[0];
    snap.send(look("detection", 2, 100, false));
    EXPECT_EQ(snap.published.size(), 1u) << snap.log;
    snap.stop();
    std::filesystem::remove_all(root);
}
