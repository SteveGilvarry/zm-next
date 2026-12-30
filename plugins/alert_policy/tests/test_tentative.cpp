// test_tentative.cpp - an object the detector isn't sure of yet raises no alert and
// no rule, and nothing is lost once it is.
#include "../../common/tests/loaded_plugin.hpp"

#include <gtest/gtest.h>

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
