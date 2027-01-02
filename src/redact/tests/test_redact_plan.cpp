// test_redact_plan.cpp - the frames that matter are the ones a detector missed.
#include "../redact_plan.hpp"

#include <gtest/gtest.h>

using namespace zm::redact;

namespace {
constexpr int kFps = 10;

Scan empty_scan(int frames) {
    Scan s;
    s.width = 1000;
    s.height = 1000;
    for (int f = 0; f < frames; ++f) s.times.push_back(f * 1000000LL / kFps);
    s.checked.assign(frames, true);
    return s;
}
// Someone walking right, 20 pixels a frame, seen from frame `a` to `b`.
void walk(Scan& s, int track, int a, int b, float x = 100, float y = 300, float step = 20, Kind kind = Kind::Person) {
    for (int f = a; f <= b; ++f) s.looks.push_back({f, kind, track, {x + step * (f - a), y, 80, 200}, 0.8f, 0});
}
void in_order(Scan& s) {
    std::stable_sort(s.looks.begin(), s.looks.end(), [](const Look& a, const Look& b) { return a.frame < b.frame; });
}
bool covers(const Cover& c, float x, float y) {
    if (c.all) return true;
    for (const auto& b : c.boxes)
        if (x >= b.x && x < b.right() && y >= b.y && y < b.bottom()) return true;
    return false;
}
bool covers(const Cover& c, const Box& b) {   // its corners and middle
    return covers(c, b.x + 1, b.y + 1) && covers(c, b.right() - 1, b.y + 1) && covers(c, b.x + 1, b.bottom() - 1) &&
           covers(c, b.right() - 1, b.bottom() - 1) && covers(c, b.x + b.w / 2, b.y + b.h / 2);
}
Choice people(std::set<int> keep = {}) {
    Choice c;
    c.people = true;
    c.keep = std::move(keep);
    return c;
}
int scan_number_at(const Scan& s, int frame, int track) {
    for (const auto& l : s.looks)
        if (l.frame == frame && l.track == track) return l.number;
    return 0;
}
// Every number the tracker's id has: a person chose them all.
std::set<int> numbers_of(Scan& s, int track) {
    number_tracks(s, {});
    std::set<int> numbers;
    for (const auto& l : s.looks)
        if (l.track == track && l.number > 0) numbers.insert(l.number);
    return numbers;
}
std::vector<Cover> plan(Scan& s, const Choice& c) {
    number_tracks(s, {});
    return plan_cover(s, c, {});
}
}  // namespace

TEST(RedactPlan, CoversBeforeTheFirstBoxAndAfterTheLast) {
    Scan s = empty_scan(150);
    walk(s, 1, 60, 80, 400, 300, 10);
    const auto out = plan(s, people());
    for (const int f : {46, 59, 60, 70, 80, 81, 94}) {
        // Where they are if they walk at the same speed throughout.
        EXPECT_TRUE(covers(out[f], {400.f + 10 * (f - 60), 300, 80, 200})) << f;
        EXPECT_FALSE(covers(out[f], 500, 900)) << f;
    }
    EXPECT_TRUE(out[5].boxes.empty());
    EXPECT_TRUE(out[135].boxes.empty());
}

TEST(RedactPlan, FillsAGapInATrack) {
    Scan s = empty_scan(60);
    walk(s, 1, 0, 20);
    walk(s, 1, 40, 59, 900);   // 20 frames later, 400 pixels on
    const auto out = plan(s, people());
    EXPECT_TRUE(covers(out[30], {100 + 20 * 20 + 200, 300, 80, 200}));
}

TEST(RedactPlan, FillsAGapBetweenTwoTracksOfOnePerson) {
    Scan s = empty_scan(60);
    walk(s, 1, 0, 20);
    walk(s, 2, 35, 59, 800);
    const auto out = plan(s, people());
    EXPECT_TRUE(covers(out[28], {500 + 300.f * 8 / 15, 300, 80, 200}));
}

TEST(RedactPlan, SomeoneSittingStillStaysCoveredThroughALongGap) {
    Scan s = empty_scan(400);
    walk(s, 1, 0, 20, 100, 300, 0);
    walk(s, 1, 300, 320, 105, 300, 0);
    const auto out = plan(s, people());
    EXPECT_TRUE(covers(out[160], {100, 300, 80, 200}));
}

TEST(RedactPlan, OneWeakLookIsCovered) {
    Scan s = empty_scan(60);
    s.looks.push_back({30, Kind::Person, 0, {400, 400, 40, 100}, 0.12f, 0});
    const auto out = plan(s, people());
    for (const int f : {11, 30, 49}) EXPECT_TRUE(covers(out[f], {400, 400, 40, 100})) << f;
    EXPECT_TRUE(out[55].boxes.empty());
}

TEST(RedactPlan, BoxesArePadded) {
    Scan s = empty_scan(30);
    walk(s, 1, 0, 29, 100, 300, 0);
    const auto out = plan(s, people());
    EXPECT_TRUE(covers(out[15], {92, 280, 96, 240}));
}

TEST(RedactPlan, AFrameNobodyCheckedIsCoveredWhole) {
    Scan s = empty_scan(10);
    s.checked[4] = false;
    const auto out = plan(s, people());
    EXPECT_TRUE(out[4].all);
    EXPECT_FALSE(out[5].all);
}

// One number for all kinds would miss people with one and cover the whole picture with another.
TEST(RedactPlan, EachKindOfModelHasItsOwnScores) {
    EXPECT_GT(scores_of("d_fine").floor, scores_of("yolox").floor);
    for (const char* format : {"nms_free", "d_fine", "rf_detr", "yolox", "not known yet"}) {
        const Scores s = scores_of(format);
        EXPECT_LT(0, s.floor) << format;
        EXPECT_LT(s.floor, s.named) << format;
        EXPECT_LT(s.named, s.sure) << format;
        EXPECT_LE(s.floor, s.track) << format;
    }
}

TEST(RedactPlan, NumbersGoByFirstAppearanceAndLeaveOutGlimpses) {
    Scan s = empty_scan(60);
    walk(s, 7, 10, 40, 100, 100, 0);
    walk(s, 3, 20, 50, 600, 600, 0);
    walk(s, 9, 5, 7, 800, 100, 0);
    in_order(s);
    const auto tracks = number_tracks(s, {});
    ASSERT_EQ(tracks.size(), 2u);
    EXPECT_EQ(tracks[0].number, 1);
    EXPECT_EQ(tracks[0].first, 10);
    EXPECT_EQ(tracks[1].first, 20);
}

TEST(RedactPlan, KeepsOnePersonVisibleAndCoversTheOther) {
    Scan s = empty_scan(40);
    walk(s, 1, 5, 30, 100, 100, 0);
    walk(s, 2, 5, 30, 600, 600, 0);
    in_order(s);
    const auto out = plan(s, people({1}));
    for (const int f : {2, 5, 15, 30, 35}) {
        EXPECT_FALSE(covers(out[f], 140, 200)) << f;
        EXPECT_TRUE(covers(out[f], {600, 600, 80, 200})) << f;
    }
}

// The tracker can swap two people as they cross, so a number never spans it.
TEST(RedactPlan, ACrossingEndsBothNumbersAndCoversBoth) {
    Scan s = empty_scan(80);
    walk(s, 1, 0, 60, 100, 300, 10);
    for (int f = 0; f <= 60; ++f) s.looks.push_back({f, Kind::Person, 2, {700 - 10.f * f, 300, 80, 200}, 0.8f, 0});
    in_order(s);
    const auto tracks = number_tracks(s, {});
    ASSERT_EQ(tracks.size(), 4u);
    std::set<int> before;
    for (const auto& t : tracks)
        if (t.first == 0) before.insert(t.number);
    ASSERT_EQ(before.size(), 2u);
    const int keep = scan_number_at(s, 0, 1);
    const auto out = plan_cover(s, people({keep}), {});
    EXPECT_FALSE(covers(out[5], 150 + 40, 400));
    EXPECT_TRUE(covers(out[30], {400, 300, 80, 200}));
    EXPECT_TRUE(covers(out[55], {650, 300, 80, 200})) << "after the crossing it may be the other person";
}

TEST(RedactPlan, ALongAbsenceEndsTheNumber) {
    Scan s = empty_scan(60);
    walk(s, 1, 0, 20, 100, 300, 0);
    walk(s, 1, 35, 59, 100, 300, 0);
    EXPECT_EQ(number_tracks(s, {}).size(), 2u);
}

TEST(RedactPlan, SomeoneInFrontOfTheKeptPersonIsStillCovered) {
    Scan s = empty_scan(30);
    walk(s, 1, 0, 29, 100, 300, 0);
    walk(s, 2, 0, 29, 150, 300, 0);   // covers a third of the first
    in_order(s);
    const auto out = plan(s, people({1}));
    EXPECT_FALSE(covers(out[15], 110, 400));
    EXPECT_TRUE(covers(out[15], {150, 300, 80, 200}));
}

TEST(RedactPlan, ASecondBoxOnTheKeptPersonDoesNotHideThem) {
    Scan s = empty_scan(30);
    walk(s, 1, 0, 29, 100, 300, 0);
    s.looks.push_back({15, Kind::Person, 0, {103, 302, 80, 200}, 0.2f, 0});
    in_order(s);
    const auto out = plan(s, people({1}));
    EXPECT_FALSE(covers(out[15], 140, 400));
}

// Someone else went out of sight here. That they may still be here is a guess, and
// the detector sees nobody but the kept person in this place.
TEST(RedactPlan, AGuessAboutSomeoneElseDoesNotHideTheKeptPerson) {
    Scan s = empty_scan(60);
    walk(s, 1, 0, 59, 100, 300, 10);
    walk(s, 2, 0, 10, 600, 300, 0);
    in_order(s);
    const auto out = plan(s, people({1}));
    EXPECT_FALSE(covers(out[50], 640, 400)) << "the kept person shows";
    EXPECT_TRUE(covers(out[50], 690, 400)) << "beside them the guess still counts";
    EXPECT_TRUE(covers(out[30], {600, 300, 80, 200})) << "and so it does before they get there";
}

// The tracker called one person 1, then 2, then 1 again.
TEST(RedactPlan, TheKeptPersonUnderTheirOtherNumberDoesNotHideThem) {
    Scan s = empty_scan(80);
    walk(s, 1, 0, 20, 500, 300, 0);
    walk(s, 2, 25, 45, 500, 300, 0);
    walk(s, 1, 50, 70, 500, 300, 0);
    in_order(s);
    number_tracks(s, {});
    const auto out = plan_cover(s, people({scan_number_at(s, 35, 2)}), {});
    EXPECT_FALSE(covers(out[35], 540, 400));
    EXPECT_TRUE(covers(out[10], {500, 300, 80, 200}));
}

// Someone walks past the kept person, and the detector loses them while they are in front.
TEST(RedactPlan, SomeoneWhoWalksPastTheKeptPersonStaysCovered) {
    Scan s = empty_scan(60);
    walk(s, 1, 0, 59, 500, 300, 0);
    walk(s, 2, 0, 19, 0, 300, 20);      // to 380, 40 before the kept person
    walk(s, 2, 32, 45, 640, 300, 20);   // and 60 after them
    in_order(s);
    const auto out = plan(s, people(numbers_of(s, 1)));
    for (int f = 20; f < 32; ++f) EXPECT_TRUE(covers(out[f], {20.f * f, 300, 80, 200})) << f;
    EXPECT_FALSE(covers(out[59], 540, 400)) << "the kept person shows again";
}

TEST(RedactPlan, SomeoneWhoWalksPastUnderAnotherNumberStaysCovered) {
    Scan s = empty_scan(60);
    walk(s, 1, 0, 59, 500, 300, 0);
    walk(s, 2, 0, 14, 0, 300, 20);      // to 280, further off than half their height
    walk(s, 3, 34, 45, 680, 300, 20);
    in_order(s);
    const auto out = plan(s, people(numbers_of(s, 1)));
    for (int f = 15; f < 34; ++f) EXPECT_TRUE(covers(out[f], {20.f * f, 300, 80, 200})) << f;
}

// Lost and found well away from the kept person, so the number goes on. They passed in
// front in between.
TEST(RedactPlan, SomeoneMissedAllTheWayPastTheKeptPersonStaysCovered) {
    Scan s = empty_scan(60);
    walk(s, 1, 0, 59, 500, 300, 0);
    walk(s, 2, 0, 10, 0, 300, 20);
    walk(s, 2, 38, 50, 760, 300, 20);
    in_order(s);
    const auto out = plan(s, people(numbers_of(s, 1)));
    for (int f = 11; f < 38; ++f) EXPECT_TRUE(covers(out[f], {20.f * f, 300, 80, 200})) << f;
}

// They can stand in front of the kept person for as long as they like.
TEST(RedactPlan, SomeoneLostBesideTheKeptPersonIsCoveredUntilSeenAgain) {
    for (const float before : {3.f, 20.f, 40.f, 90.f}) {
        Scan s = empty_scan(400);
        walk(s, 1, 0, 399, 500, 300, 0);
        walk(s, 2, 0, 19, 420 - before - 380, 300, 20);
        walk(s, 3, 300, 340, 590, 300, 20);   // here they come out again
        in_order(s);
        const auto out = plan(s, people(numbers_of(s, 1)));
        for (int f = 20; f < 300; ++f) EXPECT_TRUE(covers(out[f], {500, 300, 80, 200})) << before << " " << f;
        EXPECT_FALSE(covers(out[320], 510, 400)) << "seen again, so they are not here";
    }
}

TEST(RedactPlan, SomeoneFirstSeenBesideTheKeptPersonIsCoveredBefore) {
    Scan s = empty_scan(400);
    walk(s, 1, 0, 399, 500, 300, 0);
    walk(s, 2, 300, 330, 560, 300, 20);
    in_order(s);
    const auto out = plan(s, people(numbers_of(s, 1)));
    for (int f = 0; f < 300; ++f) EXPECT_TRUE(covers(out[f], {500, 300, 80, 200})) << f;
}

TEST(RedactPlan, TheKeptPersonShowsOnceTheyHaveMovedAwayFromWhereSomeoneWasLost) {
    Scan s = empty_scan(300);
    walk(s, 1, 0, 199, 300, 300, 0);
    walk(s, 1, 200, 240, 300, 300, 12);
    walk(s, 2, 0, 19, 390, 300, 0);
    in_order(s);
    const auto out = plan(s, people(numbers_of(s, 1)));
    EXPECT_TRUE(covers(out[190], {300, 300, 80, 200}));
    EXPECT_FALSE(covers(out[240], 300 + 40 * 12 + 40, 400));
}

// A child in front of a parent: the parent does not leave them behind by walking on.
TEST(RedactPlan, SomeoneWhoWalksWithTheKeptPersonIsNotLeftBehind) {
    Scan s = empty_scan(80);
    walk(s, 1, 0, 79, 100, 300, 10);
    for (int f = 0; f < 20; ++f) s.looks.push_back({f, Kind::Person, 2, {130 + 10.f * f, 400, 40, 100}, 0.8f, 0});
    in_order(s);
    const auto out = plan(s, people(numbers_of(s, 1)));
    for (int f = 20; f < 80; ++f) EXPECT_TRUE(covers(out[f], {100 + 10.f * f, 300, 80, 200})) << f;
}

TEST(RedactPlan, SomeoneWhoLeftThePictureIsNotBesideTheKeptPerson) {
    Scan s = empty_scan(150);
    walk(s, 1, 0, 149, 90, 300, 0);
    walk(s, 2, 0, 20, 400, 480, -20);   // out at the left edge, past the kept person's feet
    in_order(s);
    const auto out = plan(s, people(numbers_of(s, 1)));
    EXPECT_TRUE(covers(out[30], 130, 495));
    EXPECT_FALSE(covers(out[60], 130, 495));
}

// Someone that much smaller is far behind the kept person. A child is not.
TEST(RedactPlan, SomeoneFarAwayDoesNotHideAKeptPersonWhoIsNear) {
    for (const float tall : {60.f, 100.f}) {
        Scan s = empty_scan(200);
        walk(s, 1, 0, 199, 500, 300, 0);
        for (int f = 0; f < 20; ++f) s.looks.push_back({f, Kind::Person, 2, {600, 320, 0.4f * tall, tall}, 0.8f, 0});
        in_order(s);
        EXPECT_EQ(covers(plan(s, people(numbers_of(s, 1)))[150], {500, 300, 80, 200}), tall > 80) << tall;
    }
}

// The detector was never sure enough of it for a track. It is covered where it was.
TEST(RedactPlan, AWeakBoxBesideTheKeptPersonDoesNotHideThemForGood) {
    Scan s = empty_scan(200);
    walk(s, 1, 0, 199, 500, 300, 0);
    for (int f = 0; f < 20; ++f) s.looks.push_back({f, Kind::Person, 0, {600, 300, 80, 200}, 0.3f, 0});
    in_order(s);
    const auto out = plan(s, people(numbers_of(s, 1)));
    for (const int f : {0, 19, 40}) EXPECT_TRUE(covers(out[f], {600, 300, 80, 200})) << f;
    EXPECT_FALSE(covers(out[150], 540, 400));
}

// Two people were lost, and one box came back under a number of its own. The other one
// can be in front of them.
TEST(RedactPlan, WhoComesOutOfACrossingAloneIsCovered) {
    Scan s = empty_scan(200);
    walk(s, 1, 0, 19, 500, 300, 0);
    walk(s, 2, 0, 19, 60, 300, 20);
    walk(s, 3, 24, 150, 495, 300, 0);
    walk(s, 4, 151, 199, 495, 300, 0);   // and the same person again, later: nobody was there then
    in_order(s);
    const auto out = plan(s, people(numbers_of(s, 3)));
    for (int f = 24; f < 150; ++f) EXPECT_TRUE(covers(out[f], {495, 300, 80, 200})) << f;
    EXPECT_FALSE(covers(plan(s, people(numbers_of(s, 4)))[190], 530, 400));
}

// The tracker can give a standing person's number to whoever stops in front of them.
TEST(RedactPlan, ANumberDoesNotMoveToSomeoneWhoWasJustLostThere) {
    for (const int unseen : {0, 2, 5}) {
        Scan s = empty_scan(200);
        walk(s, 1, 0, 40, 500, 300, 0);
        walk(s, 2, 21, 40 - unseen, 80, 300, 20);   // at 460 on frame 40
        walk(s, 1, 41, 199, 498, 302, 0);           // from here it is the other one
        in_order(s);
        number_tracks(s, {});
        const int before = scan_number_at(s, 5, 1);
        ASSERT_GT(before, 0);
        EXPECT_NE(scan_number_at(s, 50, 1), before) << unseen;
        EXPECT_NE(scan_number_at(s, 150, 1), before) << unseen;
        const auto out = plan_cover(s, people({before}), {});
        for (int f = 41; f < 200; ++f) EXPECT_TRUE(covers(out[f], {498, 302, 80, 200})) << unseen << " " << f;
    }
}

TEST(RedactPlan, ANumberOutlastsSomeoneNearbyWhoIsMissedOnce) {
    Scan s = empty_scan(100);
    walk(s, 1, 0, 99, 500, 300, 0);
    walk(s, 2, 0, 40, 600, 300, 0);
    walk(s, 2, 43, 99, 600, 300, 0);
    in_order(s);
    EXPECT_EQ(number_tracks(s, {}).size(), 2u);
}

TEST(RedactPlan, SomeoneLostBehindTheKeptPersonStaysCovered) {
    Scan s = empty_scan(60);
    walk(s, 1, 0, 59, 500, 300, 0);
    walk(s, 2, 0, 10, 440, 300, 0);   // a quarter of them is behind the kept person
    in_order(s);
    const auto out = plan(s, people({1}));
    EXPECT_TRUE(covers(out[20], 510, 400));
}

// It can be two people close together, taken for one.
TEST(RedactPlan, AWeakBoxOnTheKeptPersonDoesNotHoldOffAGuess) {
    Scan s = empty_scan(60);
    walk(s, 1, 0, 59, 100, 300, 10);
    walk(s, 2, 0, 10, 600, 300, 0);
    for (auto& l : s.looks)
        if (l.track == 1 && l.frame == 50) l.score = 0.4f;
    in_order(s);
    const auto out = plan(s, people({1}));
    EXPECT_TRUE(covers(out[50], 640, 400));
    EXPECT_FALSE(covers(out[51], 650, 400));
}

// The second look at the copy found someone the first one had missed.
TEST(RedactPlan, WhoIsFoundLaterIsCoveredAndTheNumbersStay) {
    Scan s = empty_scan(200);
    walk(s, 1, 0, 199, 100, 300, 0);
    const auto tracks = number_tracks(s, {});
    EXPECT_FALSE(covers(plan_cover(s, people({1}), {})[100], 740, 400));
    add_found(s, {{100, Kind::Person, 0, {700, 300, 80, 200}, 0.6f}}, 1);
    const auto out = plan_cover(s, people({1}), {});
    for (const int f : {60, 90, 100, 110, 140}) EXPECT_TRUE(covers(out[f], {700, 300, 80, 200})) << f;
    EXPECT_FALSE(covers(out[199], 740, 400));
    EXPECT_FALSE(covers(out[100], 140, 400)) << "the kept person still shows";
    EXPECT_EQ(scan_number_at(s, 100, 1), 1);
}

TEST(RedactPlan, TooManyMeansOnManyPicturesAndInManyPlaces) {
    std::vector<Look> still, moving, burst;
    for (int n = 0; n < 5; ++n) {
        const Box there{100.f * static_cast<float>(n), 300, 80, 200};
        still.push_back({25 * n, Kind::Person, 0, {102.f + static_cast<float>(n), 300, 80, 200}, 0.6f});
        moving.push_back({25 * n, Kind::Person, 0, there, 0.6f});
        burst.push_back({50, Kind::Person, 0, there, 0.6f});
    }
    EXPECT_EQ(places_of(still), 1u);
    EXPECT_EQ(places_of(burst), 5u);
    for (const int pictures : {5, 40}) {
        EXPECT_FALSE(too_many(still, pictures));
        EXPECT_FALSE(too_many(burst, pictures));
        EXPECT_TRUE(too_many(moving, pictures));
    }
    EXPECT_FALSE(too_many(moving, 50));
    EXPECT_FALSE(too_many({}, 0));
}

TEST(RedactPlan, SaysHowMuchOfTheKeptPersonShows) {
    Scan s = empty_scan(60);
    walk(s, 1, 0, 19, 100, 300, 0);
    walk(s, 2, 0, 19, 140, 300, 0);   // the right half of them
    in_order(s);
    const auto tracks = number_tracks(s, {});
    Rules exact;
    exact.pad = exact.pad_least = exact.spread = 0;
    exact.extend = exact.extend_edge = exact.extend_brief = 0;
    ASSERT_EQ(tracks[0].kind, Kind::Person);
    EXPECT_NEAR(share_shown(s, tracks[0], plan_cover(s, people({1}), exact)), 0.5, 0.05);
    EXPECT_EQ(share_shown(s, tracks[0], plan_cover(s, people(), exact)), 0);
}

// The tracker joins boxes only from the third one on.
TEST(RedactPlan, TheFirstBoxesBelongToTheTrackTheyLeadInto) {
    Scan s = empty_scan(60);
    walk(s, 0, 30, 31, 100, 300, 0);
    walk(s, 1, 32, 50, 100, 300, 0);
    in_order(s);
    const auto out = plan(s, people());
    EXPECT_TRUE(covers(out[11], {100, 300, 80, 200})) << "before the first box";
    const auto kept = plan(s, people({1}));
    for (const int f : {20, 30, 31, 35, 45, 55}) EXPECT_FALSE(covers(kept[f], 140, 400)) << f;
}

TEST(RedactPlan, NumberingTwiceGivesTheSame) {
    Scan s = empty_scan(60);
    walk(s, 0, 9, 11, 100, 300, 0);
    walk(s, 1, 12, 50, 100, 300, 0);
    walk(s, 2, 10, 50, 600, 300, 0);
    in_order(s);
    const auto a = number_tracks(s, {}), b = number_tracks(s, {});
    ASSERT_EQ(a.size(), b.size());
    for (size_t i = 0; i < a.size(); ++i) EXPECT_EQ(a[i].looks, b[i].looks);
}

TEST(RedactPlan, FacesCoverTheHeadOfEveryPerson) {
    Scan s = empty_scan(30);
    walk(s, 1, 0, 29, 100, 300, 0);
    Choice c;
    c.faces = true;
    const auto out = plan(s, c);
    EXPECT_TRUE(covers(out[15], {100, 300, 80, 60}));
    EXPECT_FALSE(covers(out[15], 140, 480));
}

TEST(RedactPlan, FacesCoverAllOfAPersonWhoseHeadCouldBeAnywhere) {
    Scan s = empty_scan(30);
    for (int f = 0; f < 30; ++f) s.looks.push_back({f, Kind::Person, 1, {100, 300, 220, 200}, 0.8f, 0});
    Choice c;
    c.faces = true;
    EXPECT_TRUE(covers(plan(s, c)[15], {100, 300, 220, 200}));
}

TEST(RedactPlan, AFaceWithoutABodyIsCoveredAndTheKeptPersonsIsNot) {
    Scan s = empty_scan(30);
    walk(s, 1, 0, 29, 100, 300, 0);
    for (int f = 0; f < 30; ++f) {
        s.looks.push_back({f, Kind::Face, 0, {120, 310, 40, 40}, 0.9f, 0});
        s.looks.push_back({f, Kind::Face, 0, {700, 310, 40, 40}, 0.9f, 0});
    }
    in_order(s);
    const auto out = plan(s, people({1}));
    EXPECT_FALSE(covers(out[15], 140, 330));
    EXPECT_TRUE(covers(out[15], {700, 310, 40, 40}));
}

TEST(RedactPlan, PlatesHideTheVehicleWhenNoPlateModelRan) {
    Scan s = empty_scan(30);
    walk(s, 1, 0, 29, 100, 300, 0, Kind::Vehicle);
    Choice c;
    c.plates = true;
    EXPECT_TRUE(plan(s, c)[15].boxes.empty());
    c.plates_by_vehicle = true;
    EXPECT_TRUE(covers(plan(s, c)[15], {100, 300, 80, 200}));
}

// Nobody detects the driver behind the glass.
TEST(RedactPlan, PeopleInAMovingVehicleAreCoveredByItsWindows) {
    Scan s = empty_scan(60);
    for (int f = 10; f <= 30; ++f) s.looks.push_back({f, Kind::Vehicle, 1, {100.f + 20 * (f - 10), 300, 300, 200}, 0.8f, 0});
    for (int f = 0; f < 60; ++f) s.looks.push_back({f, Kind::Vehicle, 2, {100, 700, 300, 200}, 0.8f, 0});
    in_order(s);
    const auto out = plan(s, people());
    EXPECT_TRUE(covers(out[20], {300, 300, 300, 120}));
    EXPECT_FALSE(covers(out[20], 450, 490)) << "the wheels show";
    EXPECT_FALSE(covers(out[20], 250, 750)) << "a parked car shows";
    Choice c = people();
    c.occupants = false;
    EXPECT_TRUE(plan(s, c)[20].boxes.empty());
}

// Whoever chose the car may not have seen that someone sits in it.
TEST(RedactPlan, TheWindowsOfAKeptVehicleStayCovered) {
    Scan s = empty_scan(60);
    for (int f = 10; f <= 30; ++f) s.looks.push_back({f, Kind::Vehicle, 1, {100.f + 20 * (f - 10), 300, 300, 200}, 0.8f, 0});
    for (const bool vehicles : {false, true}) {
        Choice c = people({1});
        c.vehicles = vehicles;
        const auto out = plan(s, c);
        for (const int f : {8, 10, 20, 30, 32}) EXPECT_TRUE(covers(out[f], {100.f + 20 * (f - 10), 300, 300, 120})) << f;
        EXPECT_FALSE(covers(out[20], 450, 490)) << "the rest of it shows";
        c.occupants = false;
        EXPECT_TRUE(plan(s, c)[20].boxes.empty());
    }
}

TEST(RedactPlan, ARiderIsCoveredAboveTheCycle) {
    Scan s = empty_scan(40);
    walk(s, 1, 0, 39, 100, 300, 20, Kind::Cycle);
    EXPECT_TRUE(covers(plan(s, people())[20], {500, 110, 80, 390}));
}

TEST(RedactPlan, SomeoneLostInTheMiddleIsCoveredLongerThanAtTheEdge) {
    Scan s = empty_scan(100);
    walk(s, 1, 0, 20, 500, 300, 0);
    walk(s, 2, 0, 20, 0, 700, 0);
    in_order(s);
    const auto out = plan(s, people());
    EXPECT_TRUE(covers(out[65], {500, 300, 80, 200}));
    EXPECT_TRUE(covers(out[38], {0, 700, 80, 200}));
    EXPECT_FALSE(covers(out[45], 40, 800));
}

// They were last seen standing. A second later they can be a step to either side.
TEST(RedactPlan, TheCoverWidensAfterTheLastBox) {
    Scan s = empty_scan(60);
    walk(s, 1, 0, 20, 500, 300, 0);
    const auto out = plan(s, people());
    EXPECT_TRUE(covers(out[35], {440, 300, 200, 200}));
    EXPECT_FALSE(covers(out[21], 470, 400));
}

TEST(RedactPlan, PreviewShowsEveryTrack) {
    Scan s = empty_scan(100);
    walk(s, 1, 0, 30, 100, 100, 0);
    walk(s, 2, 10, 40, 600, 600, 0);
    walk(s, 3, 70, 90, 300, 300, 0);
    in_order(s);
    const auto tracks = number_tracks(s, {});
    const auto frames = preview_frames(s, tracks, 8);
    ASSERT_EQ(frames.size(), 2u) << "two of them are on one frame";
    std::set<int> shown;
    for (const auto& [f, numbers] : frames) shown.insert(numbers.begin(), numbers.end());
    EXPECT_EQ(shown, (std::set<int>{1, 2, 3}));
    EXPECT_EQ(preview_frames(s, tracks, 1).size(), 1u);
}
