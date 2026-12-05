#include "zone_filter.hpp"

#include <gtest/gtest.h>

using json = nlohmann::json;
using zm::zones::Rect;
using zm::zones::ZoneSet;

namespace {

struct Region { int x, y, w, h; };

// A 1000x1000 frame: the left half is Active, a strip along the top is Inactive.
ZoneSet two_zone_set() {
    ZoneSet z;
    z.load(json::parse(R"([
        {"name": "yard", "type": "Active", "points": [[0,0],[500,0],[500,1000],[0,1000]]},
        {"name": "sky", "type": "Inactive", "points": [[0,0],[1000,0],[1000,100],[0,100]]}
    ])"));
    z.resolve(1000, 1000);
    return z;
}

}  // namespace

TEST(ZoneFilter, NoZonesMeansNothingLoaded) {
    ZoneSet z;
    EXPECT_EQ(z.load(json::array()), 0u);
    EXPECT_TRUE(z.empty());
    EXPECT_EQ(z.load(json::parse(R"({"not": "an array"})")), 0u);
}

TEST(ZoneFilter, RectangleOverlapCases) {
    const std::vector<zm::zones::Pt> tri = {{100, 100}, {300, 100}, {200, 300}};
    EXPECT_TRUE(zm::zones::rect_overlaps_polygon({150, 120, 20, 20}, tri));    // rect inside polygon
    EXPECT_TRUE(zm::zones::rect_overlaps_polygon({0, 0, 1000, 1000}, tri));    // polygon inside rect
    EXPECT_TRUE(zm::zones::rect_overlaps_polygon({190, 50, 20, 300}, tri));    // edges cross, no vertex inside
    EXPECT_FALSE(zm::zones::rect_overlaps_polygon({400, 400, 50, 50}, tri));   // apart
    EXPECT_FALSE(zm::zones::rect_overlaps_polygon({100, 260, 30, 30}, tri));   // in the bounding box, outside the triangle
    EXPECT_FALSE(zm::zones::rect_overlaps_polygon({150, 120, 0, 20}, tri));    // empty rect
}

TEST(ZoneFilter, ActiveZoneLimitsWhatCounts) {
    const ZoneSet z = two_zone_set();
    EXPECT_TRUE(z.counts({100, 500, 50, 50}));    // inside the yard
    EXPECT_TRUE(z.counts({480, 500, 100, 50}));   // straddles the yard's edge
    EXPECT_FALSE(z.counts({700, 500, 50, 50}));   // right half: no counting zone
}

TEST(ZoneFilter, InactiveZoneWinsOverActive) {
    const ZoneSet z = two_zone_set();
    EXPECT_FALSE(z.counts({100, 20, 40, 40}));    // centred in the sky strip, also in the yard
    EXPECT_TRUE(z.counts({100, 60, 40, 200}));    // touches the strip, centred below it
}

TEST(ZoneFilter, OnlyInactiveZonesLeaveTheRestOfTheFrameCounting) {
    ZoneSet z;
    z.load(json::parse(R"([{"name": "road", "type": "inactive", "points": [[0,0],[100,0],[100,100],[0,100]]}])"));
    z.resolve(1000, 1000);
    EXPECT_FALSE(z.counts({40, 40, 20, 20}));
    EXPECT_TRUE(z.counts({500, 500, 20, 20}));
}

TEST(ZoneFilter, PreclusiveMotionSuppressesTheFrame) {
    ZoneSet z;
    z.load(json::parse(R"([
        {"name": "yard", "type": "Active", "points": [[0,0],[500,0],[500,1000],[0,1000]]},
        {"name": "tree", "type": "Preclusive", "points": [[800,800],[1000,800],[1000,1000],[800,1000]]}
    ])"));
    z.resolve(1000, 1000);
    const std::vector<Region> yardOnly = {{100, 100, 50, 50}, {700, 100, 50, 50}};
    const auto kept = z.filter_motion(yardOnly);
    ASSERT_EQ(kept.size(), 1u);
    EXPECT_EQ(kept[0].x, 100);
    const std::vector<Region> withTree = {{100, 100, 50, 50}, {850, 850, 50, 50}};
    EXPECT_TRUE(z.filter_motion(withTree).empty());
}

TEST(ZoneFilter, PercentPointsFollowTheFrameSize) {
    ZoneSet z;
    z.load(json::parse(R"([{"name": "left", "type": "Active", "units": "percent",
                            "points": [[0,0],[50,0],[50,100],[0,100]]}])"));
    z.resolve(1920, 1080);
    EXPECT_TRUE(z.counts({900, 500, 20, 20}));
    EXPECT_FALSE(z.counts({1000, 500, 20, 20}));
    z.resolve(640, 480);                          // a stream switch re-scales the zone
    EXPECT_TRUE(z.counts({300, 200, 10, 10}));
    EXPECT_FALSE(z.counts({900, 500, 20, 20}));
}

TEST(ZoneFilter, SkipsPrivacyShortAndUnknownZones) {
    ZoneSet z;
    std::vector<std::string> skipped;
    const size_t n = z.load(json::parse(R"([
        {"name": "mask", "type": "Privacy", "points": [[0,0],[10,0],[10,10]]},
        {"name": "line", "type": "Active", "points": [[0,0],[10,0]]},
        {"name": "odd", "type": "Sideways", "points": [[0,0],[10,0],[10,10]]},
        {"name": "ok", "type": "Inclusive", "points": [[0,0],[10,0],[10,10]]}
    ])"), &skipped);
    EXPECT_EQ(n, 1u);
    EXPECT_EQ(skipped.size(), 2u);   // Privacy is expected, so it is not reported
}

TEST(ZoneFilter, LowestActiveThresholdIsUsed) {
    ZoneSet z;
    z.load(json::parse(R"([
        {"name": "a", "type": "Active", "min_pixel_threshold": 40, "points": [[0,0],[10,0],[10,10]]},
        {"name": "b", "type": "Active", "min_pixel_threshold": 25, "points": [[0,0],[10,0],[10,10]]},
        {"name": "c", "type": "Inactive", "min_pixel_threshold": 5, "points": [[0,0],[10,0],[10,10]]}
    ])"));
    EXPECT_EQ(z.min_pixel_threshold(), 25);
}

TEST(ZoneFilter, NamesListsCountingZonesOnly) {
    const ZoneSet z = two_zone_set();
    EXPECT_EQ(z.names({100, 500, 50, 50}), std::vector<std::string>{"yard"});
    EXPECT_TRUE(z.names({700, 500, 50, 50}).empty());
}
