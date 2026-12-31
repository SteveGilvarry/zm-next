#include "../confirm_objects.hpp"

#include <gtest/gtest.h>

using zm::gate::Box;
using zm::gate::ConfirmObjects;

namespace {
using Marks = std::vector<bool>;
constexpr float kPixel = 3;   // a 1920 wide picture for a detector that takes 640
constexpr float kPersonW = 40, kPersonH = 120;
Box person(float x, float y = 300, float score = 0.6f) { return {0, score, x, y, kPersonW, kPersonH}; }
Box car(float x, float y = 500) { return {2, 0.6f, x, y, 300, 180}; }

// One look every `step` seconds, each with these people in it.
struct Watch {
    ConfirmObjects& confirm;
    double t = 0, step = 0.2;
    Marks look(const std::vector<Box>& boxes) {
        std::vector<std::string> kinds;
        for (const auto& b : boxes) kinds.push_back(b.class_id == 0 ? "person" : "car");
        return look(boxes, kinds);
    }
    Marks look(const std::vector<Box>& boxes, const std::vector<std::string>& kinds) {
        t += step;
        return confirm.tentative(t, boxes, kinds, kPixel);
    }
};
}  // namespace

TEST(ConfirmObjects, OneLookIsEnoughByDefault) {
    ConfirmObjects confirm;
    Watch w{confirm};
    EXPECT_EQ(w.look({person(100)}), Marks({false}));
    EXPECT_FALSE(confirm.wants_another_look());
}

TEST(ConfirmObjects, AFlickerOfOnePictureNeverCounts) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    for (int i = 0; i < 50; ++i) {   // in the same place, but not often enough to be one thing
        EXPECT_EQ(w.look({person(100)}), Marks({true})) << i;
        for (int j = 0; j < 20; ++j) w.look({});
    }
}

// Not even when there are many of them, all over the picture.
TEST(ConfirmObjects, FlickersFarApartDontAddUp) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    for (int i = 0; i < 50; ++i) EXPECT_EQ(w.look({person(static_cast<float>(i % 8) * 240)}), Marks({true})) << i;
}

TEST(ConfirmObjects, ASlowWalkCountsFromTheThirdLook) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    EXPECT_EQ(w.look({person(100)}), Marks({true}));
    EXPECT_EQ(w.look({person(114)}), Marks({true}));
    for (int i = 2; i < 100; ++i) EXPECT_EQ(w.look({person(100 + 14.0f * i)}), Marks({false})) << i;
}

// Missing somebody who stands there is worse than an alarm too many. The pre-roll is 5 s,
// at any rate of looks.
TEST(ConfirmObjects, SomebodyWhoStandsThereCountsAfterThreeSeconds) {
    for (const double step : {0.1, 0.2, 0.5, 1.0}) {
        ConfirmObjects confirm(3);
        Watch w{confirm, 0, step};
        for (int i = 0; i < 60; ++i) EXPECT_EQ(w.look({person(100)}), Marks({i * step < 3 - 1e-6})) << step << " " << i;
    }
}

// The recording must not end because the detector loses them for a moment.
TEST(ConfirmObjects, SomebodyWhoStandsThereGoesOnCounting) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    for (int i = 0; i < 20; ++i) w.look({person(100)});
    for (int i = 0; i < 40; ++i) w.look({});   // 8 s
    EXPECT_EQ(w.look({person(100)}), Marks({false}));
}

// Half hidden, so the detector finds them in every other look.
TEST(ConfirmObjects, SomebodyFoundInHalfTheLooksCounts) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    int first = -1;
    for (int i = 0; i < 25 && first < 0; ++i) {
        if (i % 2) w.look({});
        else if (!w.look({person(100)})[0]) first = i;
    }
    EXPECT_GE(first, 15);
    EXPECT_LE(first, 17);
}

TEST(ConfirmObjects, APersonFoundNowAndThenInOnePlaceDoesNot) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    for (int i = 0; i < 300; ++i) {
        if (i % 3) w.look({});
        else EXPECT_EQ(w.look({person(100)}), Marks({true})) << i;
    }
}

// Somebody who walks up and then works at a door: an arm goes out and back, the head goes
// down, the feet stay where they are. The gate opens for five seconds of that at a time.
TEST(ConfirmObjects, SomebodyWhoWorksInOneSpotStartsEachRecording) {
    for (const double quiet : {8.0, 12.0, 30.0, 300.0}) {
        ConfirmObjects confirm(3);
        Watch w{confirm};
        for (int i = 0; i < 20; ++i) w.look({person(100 + 14.0f * i)});
        for (int burst = 0; burst < 8; ++burst) {
            w.t += quiet;
            int first = -1;
            for (int i = 0; i < 25; ++i) {
                const float arm = i % 10 < 5 ? 25.0f : 0.0f, head = i % 14 < 5 ? 20.0f : 0.0f;
                if (!w.look({{0, 0.6f, 366, 300 + head, kPersonW + arm, kPersonH - head}})[0] && first < 0) first = i;
            }
            EXPECT_GE(first, 0) << quiet << " s, " << burst;
            EXPECT_LE(first, 16) << "longer than the pre-roll allows";
        }
    }
}

// Some cameras do this all day.
TEST(ConfirmObjects, ATimestampThatGoesBackALittleChangesNothing) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    for (int i = 0; i < 20; ++i) w.look({person(100)});
    for (int i = 0; i < 50; ++i) {
        w.t -= i % 10 ? 0 : 0.25;
        EXPECT_EQ(w.look({person(100)}), Marks({false})) << i;
    }
}

TEST(ConfirmObjects, SomebodyWhoStandsThereCountsAgainWhenTheClockRestarts) {
    ConfirmObjects confirm(3);
    Watch w{confirm, 1000};
    for (int i = 0; i < 20; ++i) w.look({person(100)});
    w.t = 0;
    Marks last;
    for (int i = 0; i < 20; ++i) last = w.look({person(100)});
    EXPECT_EQ(last, Marks({false}));
}

// Taken for a person as often as not. D-FINE S gave these boxes. It counts once, as nobody
// can tell it from somebody who stands there, and then that place has had its alarm.
TEST(ConfirmObjects, ALitWindowThatComesAndGoesCountsOnce) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    const std::vector<Box> window = {{0, 0.61f, 1095, 231, 24, 54}, {0, 0.61f, 1093, 231, 29, 56}, {0, 0.51f, 1090, 228, 26, 55},
                                     {0, 0.51f, 1092, 229, 27, 59}, {0, 0.51f, 1094, 229, 27, 54}};
    int times = 0;
    for (int round = 0; round < 20; ++round) {
        bool counted = false;
        for (size_t i = 0; i < 50; ++i) counted |= !w.look({window[i % 5]})[0];
        times += counted;
        for (int i = 0; i < 100; ++i) w.look({});
    }
    EXPECT_EQ(times, 1);
    // Somebody who walks past it still counts.
    w.look({{0, 0.6f, 1060, 230, 26, 55}});
    w.look({{0, 0.6f, 1078, 230, 26, 55}});
    EXPECT_EQ(w.look({{0, 0.6f, 1094, 230, 26, 55}}), Marks({false}));
}

// Somebody who left on their own feet doesn't use the place up for the next one.
TEST(ConfirmObjects, TheNextOneToStandThereCountsToo) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    for (int round = 0; round < 3; ++round) {
        bool counted = false;
        for (int i = 0; i < 25; ++i) counted |= !w.look({person(100)})[0];
        EXPECT_TRUE(counted) << round;
        for (int i = 0; i < 5; ++i) w.look({person(110 + 15.0f * i)});
        for (int i = 0; i < 50; ++i) w.look({});
    }
}

// The same detector on a parked car 14 by 8 of its own pixels large.
TEST(ConfirmObjects, ASmallParkedCarNeverCounts) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    const std::vector<std::vector<float>> boxes = {
        {1554, 237, 41, 20}, {1554, 237, 42, 19}, {1555, 229, 40, 24}, {1554, 228, 41, 25}, {1552, 236, 43, 21}, {1555, 228, 41, 25},
        {1556, 225, 38, 29}, {1553, 236, 41, 19}, {1554, 227, 40, 26}, {1554, 235, 38, 19}, {1554, 223, 41, 30}, {1555, 226, 40, 28},
        {1555, 229, 41, 27}, {1556, 226, 38, 30}, {1555, 226, 38, 28}, {1553, 229, 42, 24}, {1555, 224, 39, 32}, {1554, 234, 39, 22}};
    for (size_t i = 0; i < 500; ++i) {
        const auto& b = boxes[i % boxes.size()];
        EXPECT_EQ(w.look({{2, 0.6f, b[0], b[1], b[2], b[3]}}, {"car"}), Marks({true})) << i;
    }
}

// The gate cuts out the part of the picture that changed, and that can end in the
// middle of a parked car. Real boxes too.
TEST(ConfirmObjects, AParkedCarThatIsCutOffHasNotMoved) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    const std::vector<std::vector<float>> boxes = {
        {1828.0f, 462.4f, 91.8f, 111.7f}, {1828.2f, 466.5f, 83.6f, 107.0f}, {1826.6f, 466.2f, 69.2f, 107.7f},
        {1828.0f, 473.1f, 51.9f, 100.9f}, {1828.4f, 472.2f, 51.5f, 101.3f}, {1827.3f, 464.3f, 84.4f, 109.6f},
        {1829.3f, 473.7f, 50.5f, 98.4f}, {1825.2f, 470.1f, 70.7f, 104.8f}, {1826.1f, 461.1f, 93.6f, 112.2f}};
    for (size_t i = 0; i < 500; ++i) {
        const auto& b = boxes[i % boxes.size()];
        EXPECT_EQ(w.look({{2, 0.8f, b[0], b[1], b[2], b[3]}}, {"car"}), Marks({true})) << i;
    }
}

TEST(ConfirmObjects, AParkedCarCountsOnceItMoves) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    for (int i = 0; i < 100; ++i) EXPECT_EQ(w.look({car(100)}), Marks({true}));
    EXPECT_EQ(w.look({car(120)}), Marks({true}));   // the one next to it, or a part of it, looks like that too
    EXPECT_EQ(w.look({car(140)}), Marks({false}));
    for (int i = 0; i < 30; ++i) EXPECT_EQ(w.look({car(100)}), Marks({false}));   // and back again it still does
}

// 20 m away and coming at 1.4 m/s: the box only grows.
TEST(ConfirmObjects, SomeoneComingStraightAtTheCameraCounts) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    double after = -1;
    for (int i = 0; i < 50 && after < 0; ++i) {
        const float h = static_cast<float>(4000 / (20 - 1.4 * i * w.step));
        if (!w.look({{0, 0.6f, 600 - h / 6, 300 - h / 2, h / 3, h}}, {"person"})[0]) after = i * w.step;
    }
    EXPECT_GT(after, 0);
    EXPECT_LT(after, 4);   // the pre-roll is 5 s
}

// Two wrong finds beside each other, of very different sizes.
TEST(ConfirmObjects, ABoxThreeTimesTheSizeIsSomethingElse) {
    ConfirmObjects confirm(2);
    Watch w{confirm};
    for (int i = 0; i < 20; ++i) {
        EXPECT_EQ(w.look({{2, 0.5f, 1190, 188, 39, 28}}, {"car"}), Marks({true}));
        EXPECT_EQ(w.look({{2, 0.5f, 1188, 175, 102, 41}}, {"car"}), Marks({true}));
    }
}

// Two looks a second at someone running past: the boxes don't touch.
TEST(ConfirmObjects, AFastCrossingCounts) {
    ConfirmObjects confirm(3);
    Watch w{confirm, 0, 0.5};
    EXPECT_EQ(w.look({person(0)}), Marks({true}));
    EXPECT_EQ(w.look({person(170)}), Marks({true}));
    EXPECT_EQ(w.look({person(340)}), Marks({false}));
}

// How far they go between two looks depends on the time between them.
TEST(ConfirmObjects, SomethingFastCountsAtFewLooksASecond) {
    struct Case { const char* what; double per_second, kmh; };
    for (const Case& c : {Case{"person", 1, 10}, {"person", 2, 20}, {"car", 1, 30}, {"car", 2, 50}, {"car", 3, 80}}) {
        ConfirmObjects confirm(3);
        Watch w{confirm, 0, 1 / c.per_second};
        const bool one = std::string(c.what) == "person";
        const float step = static_cast<float>(c.kmh / 3.6 / c.per_second * (one ? kPersonH / 1.75 : 300 / 4.5));
        w.look({one ? person(0) : car(0)});
        w.look({one ? person(step) : car(step)});
        EXPECT_EQ(w.look({one ? person(2 * step) : car(2 * step)}), Marks({false})) << c.what << " " << c.kmh << " km/h, " << c.per_second << " a second";
    }
}

// The gate was shut for a while. That doesn't make the car two places on the same one.
TEST(ConfirmObjects, APauseDoesntLinkWhatIsFarApart) {
    ConfirmObjects confirm(2);
    Watch w{confirm};
    for (int i = 0; i < 20; ++i) {
        for (int j = 0; j < 3; ++j) w.look({});
        EXPECT_EQ(w.look({car(i % 2 ? 100 : 800)}), Marks({true})) << i;
        w.t += 5;
    }
}

// Two wrong finds at one look a second, of a post and of something next to it.
TEST(ConfirmObjects, SomethingFarAwayOfAnotherSizeIsSomethingElse) {
    ConfirmObjects confirm(2);
    Watch w{confirm, 0, 1};
    for (int i = 0; i < 20; ++i) {
        EXPECT_EQ(w.look({{0, 0.4f, 972, 195, 8, 20}}, {"person"}), Marks({true})) << i;
        EXPECT_EQ(w.look({{0, 0.4f, 1005, 199, 11, 39}}, {"person"}), Marks({true})) << i;
        for (int j = 0; j < 6; ++j) w.look({});
    }
}

TEST(ConfirmObjects, ACarThatComesIntoThePictureCounts) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    w.look({{2, 0.6f, 0, 500, 60, 180}});   // the front of it
    w.look({{2, 0.6f, 0, 500, 240, 180}});
    EXPECT_EQ(w.look({car(150)}), Marks({false}));
}

TEST(ConfirmObjects, ALookThatMissesItDoesntStartOver) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    w.look({person(100)});
    w.look({});
    w.look({person(120)});
    w.look({});
    w.look({});
    EXPECT_EQ(w.look({person(150)}), Marks({false}));
}

TEST(ConfirmObjects, TwoObjectsEachCountForThemselves) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    w.look({person(100)});
    w.look({person(115)});
    EXPECT_EQ(w.look({person(130), person(900)}), Marks({false, true}));
    EXPECT_EQ(w.look({person(885), person(145)}), Marks({true, false}));   // in another order
    EXPECT_EQ(w.look({person(160), person(870)}), Marks({false, false}));
}

// Two people beside each other are two in each look, not one seen twice.
TEST(ConfirmObjects, BoxesOfOneLookDontVouchForEachOther) {
    ConfirmObjects confirm(2);
    Watch w{confirm};
    EXPECT_EQ(w.look({person(100), person(130)}), Marks({true, true}));
    EXPECT_EQ(w.look({person(114), person(144), person(172)}), Marks({false, false, true}));
}

TEST(ConfirmObjects, ACarThatIsATruckInTheNextPictureIsOneThing) {
    ConfirmObjects confirm(2);
    Watch w{confirm};
    w.look({car(100)}, {"car"});
    EXPECT_EQ(w.look({person(200, 500)}, {"person"}), Marks({true}));
    EXPECT_EQ(w.look({car(200)}, {"truck"}), Marks({false}));
}

// The first look may have been the last before the gate shut.
TEST(ConfirmObjects, AsksForAnotherLookAtWhatItHasSeenOnce) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    EXPECT_FALSE(confirm.wants_another_look());
    for (int i = 0; i < 2; ++i) {
        w.look({car(100)});
        EXPECT_TRUE(confirm.wants_another_look());
    }
    w.look({car(100)});
    EXPECT_FALSE(confirm.wants_another_look());   // if it moves, the gate opens for it
}

// The gate doesn't open for somebody who stands still.
TEST(ConfirmObjects, AsksForAPersonUntilTheyCount) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    for (int i = 0; i < 15; ++i) {
        w.look({person(100)});
        EXPECT_TRUE(confirm.wants_another_look()) << i;
    }
    EXPECT_EQ(w.look({person(100)}), Marks({false}));
    EXPECT_FALSE(confirm.wants_another_look());
}

// It can only count by moving, and the gate opens for that.
TEST(ConfirmObjects, DoesntAskForSomebodyWhereAPlaceHadItsTurn) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    for (int i = 0; i < 20; ++i) w.look({person(100)});
    for (int i = 0; i < 60; ++i) w.look({});
    for (int i = 0; i < 3; ++i) EXPECT_EQ(w.look({person(100)}), Marks({true}));
    EXPECT_FALSE(confirm.wants_another_look());
}

TEST(ConfirmObjects, StopsAskingWhenItIsGone) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    w.look({person(100)});
    int more = 0;
    while (confirm.wants_another_look() && more < 100) { w.look({}); ++more; }
    EXPECT_EQ(more, 6);
}

// Something else moves at the other end of the picture, and the detector only looks there.
TEST(ConfirmObjects, ALookElsewhereDoesntCountAgainstIt) {
    ConfirmObjects confirm(3);
    const Box here{-1, 0, 0, 200, 640, 640}, there{-1, 0, 1200, 200, 640, 640};
    confirm.tentative(0, {person(100)}, {"person"}, kPixel, {}, {here});
    for (int i = 1; i < 20; ++i) confirm.tentative(i * 0.1, {}, {}, kPixel, {}, {there});
    const auto again = confirm.look_again({there});
    ASSERT_EQ(again.size(), 1u);
    EXPECT_EQ(again[0].x, here.x);
    EXPECT_TRUE(confirm.look_again({there, here}).empty());
    EXPECT_EQ(confirm.tentative(2.5, {person(100)}, {"person"}, kPixel, {}, {there, here}), Marks({true}));
    EXPECT_EQ(confirm.tentative(3, {person(100)}, {"person"}, kPixel, {}, {there, here}), Marks({false}));
}

// A parked car that something woke the detector for.
TEST(ConfirmObjects, DoesntAskForWhatIsStill) {
    ConfirmObjects confirm(3);
    confirm.tentative(1, {car(100)}, {"car"}, kPixel, {true});
    EXPECT_FALSE(confirm.wants_another_look());
}

TEST(ConfirmObjects, WhatWasThereMinutesAgoDoesntCount) {
    ConfirmObjects confirm(2);
    EXPECT_EQ(confirm.tentative(0, {person(100)}, {"person"}, kPixel), Marks({true}));
    EXPECT_EQ(confirm.tentative(60, {person(130)}, {"person"}, kPixel), Marks({true}));
    EXPECT_EQ(confirm.tentative(5, {person(100)}, {"person"}, kPixel), Marks({true}));   // the clock went back
}

TEST(ConfirmObjects, StartsOverForAPictureOfAnotherSize) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    w.look({person(100)});
    w.look({person(120)});
    confirm.start_over();
    EXPECT_FALSE(confirm.wants_another_look());
    EXPECT_TRUE(confirm.look_again().empty());
    EXPECT_EQ(w.look({person(140)}), Marks({true}));
}

// Looks can be seconds apart when the rate is limited that far.
TEST(ConfirmObjects, WorksWithALookEveryTwentySeconds) {
    ConfirmObjects confirm(2, 20);
    EXPECT_EQ(confirm.tentative(0, {person(100)}, {"person"}, kPixel), Marks({true}));
    EXPECT_EQ(confirm.tentative(20, {person(120)}, {"person"}, kPixel), Marks({false}));
}

// A post, a lamp or a parked car far away, looked at closely because something moved
// next to it. In 1080p.
TEST(ConfirmObjects, WhatIsVerySmallAndJustStandsThereNeverCounts) {
    ConfirmObjects confirm(3);
    const Box post{0, 0.6f, 972, 194, 8, 22};
    for (int i = 0; i < 50; ++i) {
        const Box car{2, 0.6f, 500.0f + 10 * i, 210, 26, 14};   // not even when it moves
        EXPECT_EQ(confirm.tentative(i * 0.2, {post, car}, {"person", "car"}, kPixel, {}, {}, 1080), Marks({true, true})) << i;
    }
    EXPECT_FALSE(confirm.wants_another_look());
}

// At the end of a long drive: 1/60 of the height.
TEST(ConfirmObjects, SomebodyVerySmallCountsOnceTheyMove) {
    ConfirmObjects confirm(3);
    Marks last;
    for (int i = 0; i < 20; ++i) {   // standing there
        last = confirm.tentative(i * 0.2, {{0, 0.6f, 500, 300, 7, 18}}, {"person"}, kPixel, {}, {}, 1080);
        EXPECT_EQ(last, Marks({true})) << i;
    }
    for (int i = 0; i < 6; ++i) last = confirm.tentative(4 + i * 0.2, {{0, 0.6f, 503.0f + 3 * i, 300, 7, 18}}, {"person"}, kPixel, {}, {}, 1080);
    EXPECT_EQ(last, Marks({false}));
}

TEST(ConfirmObjects, SomebodyATwentiethOfThePictureHighCounts) {
    ConfirmObjects confirm(3);
    Marks last;
    for (int i = 0; i < 3; ++i) last = confirm.tentative(i * 0.2, {{0, 0.6f, 500.0f + 9 * i, 300, 18, 54}}, {"person"}, kPixel, {}, {}, 1080);
    EXPECT_EQ(last, Marks({false}));
}

// Three cars parked in a row at the back, partly hidden. The detector finds now one of
// them, now a part of one, now two as one. In 1080p.
constexpr Box kRow[] = {{2, 0.5f, 250, 357, 60, 20}, {2, 0.8f, 315, 355, 54, 45}, {2, 0.6f, 257, 357, 94, 38}, {2, 0.7f, 315, 367, 20, 28},
                        {2, 0.5f, 188, 361, 110, 60}, {2, 0.8f, 334, 369, 38, 40}, {2, 0.8f, 286, 352, 80, 48}};
// Each run is one opening of the gate, with seconds between them. In none does the box go the
// same way twice in a row: by its boxes alone that would be a car that drives past.
const std::vector<std::vector<int>> kRuns = {{3, 3, 3, 0, 0, 0, 0}, {1, 3, 3, 1, 1}, {0, 0, 1, 3, 1}, {1, 6, 1, 5, 1}, {2, 2, 1, 2, 1}, {4, 4, 1, 3, 0, 4}, {0, 2, 0, 1, 6, 1}};
void watch_the_row(Watch& w) {
    for (int round = 0; round < 5; ++round)
        for (const auto& run : kRuns) {
            for (const int k : run) w.look({kRow[k]});
            w.t += 5;
        }
}

TEST(ConfirmObjects, ParkedCarsThatSwapBoxesNeverCount) {
    for (const double quiet : {2.4, 5.0, 12.0, 60.0}) {
        ConfirmObjects confirm(3);
        Watch w{confirm};
        for (int round = 0; round < 5; ++round)
            for (const auto& run : kRuns) {
                for (const int k : run) EXPECT_EQ(w.look({kRow[k]}), Marks({true})) << quiet << " " << round << " " << k;
                w.t += quiet;
            }
    }
}

// Something in the scene that is now a truck and now a smaller car inside it. Something
// else there is now and then a person.
TEST(ConfirmObjects, OneThingThatIsNowATruckAndNowACarNeverCounts) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    const Box truck{7, 0.5f, 1330, 257, 170, 119}, high{7, 0.6f, 1325, 256, 184, 243}, part{2, 0.6f, 1373, 294, 73, 86}, somebody{0, 0.5f, 1304, 557, 181, 210};
    for (int round = 0; round < 20; ++round) {
        for (const Box& b : {truck, truck, truck, part, part, part, truck, high}) EXPECT_EQ(w.look({b}, {b.class_id == 7 ? "truck" : "car"}), Marks({true})) << round;
        EXPECT_EQ(w.look({somebody}), Marks({true}));
        w.t += round % 3 * 4;
    }
}

TEST(ConfirmObjects, ACarThatDrivesOffFromTheRowCounts) {
    for (const float speed : {8.0f, 15.0f, 40.0f}) {   // pixels in a look; the first at a walk
        ConfirmObjects confirm(3);
        Watch w{confirm};
        watch_the_row(w);
        int first = -1;
        for (int i = 1; i < 20 && first < 0; ++i)
            if (!w.look({{2, 0.8f, 315 - speed * static_cast<float>(i), 355 + speed / 4 * static_cast<float>(i), 54, 45}})[0]) first = i;
        EXPECT_GE(first, 1) << speed;
        EXPECT_LE(first, 5) << speed;   // well inside the pre-roll
    }
}

// Rolling out: slower than the boxes of the row differ from each other. The pre-roll is 5 s.
TEST(ConfirmObjects, ACarThatCreepsOutOfTheRowCountsWithinThreeSeconds) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    watch_the_row(w);
    int first = -1;
    for (int i = 1; i < 40 && first < 0; ++i)
        if (!w.look({{2, 0.8f, 315 - 4.0f * static_cast<float>(i), 355 + static_cast<float>(i), 54, 45}})[0]) first = i;
    EXPECT_GE(first, 1);
    EXPECT_LE(first, 15);
}

// Behind the others, where only a part of it shows that gets smaller as it goes: too little for a second step.
TEST(ConfirmObjects, ACarThatGoesBehindAnotherCounts) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    const Box shows[] = {{2, 0.6f, 645, 72, 118, 38}, {2, 0.6f, 644, 71, 117, 38}, {2, 0.6f, 644, 72, 115, 38}, {2, 0.6f, 644, 73, 114, 36}, {2, 0.6f, 644, 71, 110, 38},
                         {2, 0.6f, 643, 71, 107, 38}, {2, 0.6f, 642, 71, 105, 38}, {2, 0.6f, 635, 71, 88, 37}};
    Marks last;
    for (const Box& b : shows) last = w.look({b});
    EXPECT_EQ(last, Marks({false}));
}

TEST(ConfirmObjects, SomebodyWhoWalksBetweenTheParkedCarsCounts) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    watch_the_row(w);
    for (int i = 0; i < 12; ++i)
        EXPECT_EQ(w.look({kRow[kRuns[2][i % 5]], {0, 0.7f, 345 - 8.0f * static_cast<float>(i), 370, 20, 56}}), Marks({true, i < 2})) << i;
}

// At a gate, for five seconds.
TEST(ConfirmObjects, ACarThatStopsAndGoesOnCounts) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    for (int i = 0; i < 25; ++i) w.look({car(160)});
    w.look({car(220)});
    EXPECT_EQ(w.look({car(280)}), Marks({false}));
}

// Cars that wait in the same place one after the other: the place says nothing about them.
TEST(ConfirmObjects, EachCarOfAQueueCounts) {
    ConfirmObjects confirm(3);
    Watch w{confirm};
    for (int n = 0; n < 10; ++n) {
        Marks last;
        for (int i = 0; i < 20; ++i) w.look({car(600)});
        for (int i = 1; i < 6; ++i) last = w.look({car(600 + 60.0f * static_cast<float>(i))});
        EXPECT_EQ(last, Marks({false})) << n;
        for (int i = 0; i < 60; ++i) w.look({});
    }
}

// With a look or two a second it is gone before it can go on the same way.
TEST(ConfirmObjects, AParkedCarCountsFromItsFirstStepAtFewLooksASecond) {
    for (const double step : {0.5, 1.0, 5.0}) {
        ConfirmObjects confirm(3, step);
        Watch w{confirm, 0, step};
        for (int i = 0; i < 20; ++i) EXPECT_EQ(w.look({car(100)}), Marks({true})) << step;
        EXPECT_EQ(w.look({car(250)}), Marks({false})) << step;
    }
}
