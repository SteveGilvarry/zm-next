#include "../tracker_core.hpp"

#include <gtest/gtest.h>
#include <set>
#include <vector>

using namespace zm::tracker;

namespace {
Det makeDet(float x, float y, float w, float h, int cls = 0, float conf = 0.9f) {
    Det d;
    d.x = x; d.y = y; d.w = w; d.h = h;
    d.class_id = cls; d.confidence = conf;
    return d;
}
}  // namespace

TEST(IouTest, IdenticalBoxesIsOne) {
    EXPECT_FLOAT_EQ(iou(0, 0, 10, 10, 0, 0, 10, 10), 1.0f);
}

TEST(IouTest, NoOverlapIsZero) {
    EXPECT_FLOAT_EQ(iou(0, 0, 10, 10, 100, 100, 10, 10), 0.0f);
}

TEST(IouTest, HalfOverlapKnownValue) {
    // Two 10x10 boxes overlapping in a 5x10 strip.
    // inter = 5*10 = 50; union = 100 + 100 - 50 = 150; iou = 1/3.
    EXPECT_NEAR(iou(0, 0, 10, 10, 5, 0, 10, 10), 1.0f / 3.0f, 1e-5);
}

TEST(IouTest, DegenerateBoxIsZero) {
    EXPECT_FLOAT_EQ(iou(0, 0, 0, 10, 0, 0, 10, 10), 0.0f);
    EXPECT_FLOAT_EQ(iou(0, 0, 10, 10, 0, 0, 10, 0), 0.0f);
}

// Two overlapping detections across enough update() calls keep the SAME id.
TEST(TrackerTest, OverlappingDetectionsKeepSameId) {
    Tracker tr(0.3f, 30, /*min_hits=*/3);

    std::vector<Det> a = {makeDet(0, 0, 10, 10)};
    auto r1 = tr.update(a);   // hits=1 -> tentative, id 0
    EXPECT_EQ(r1[0], 0);

    std::vector<Det> b = {makeDet(1, 0, 10, 10)};
    auto r2 = tr.update(b);   // hits=2 -> still tentative
    EXPECT_EQ(r2[0], 0);

    std::vector<Det> c = {makeDet(2, 0, 10, 10)};
    auto r3 = tr.update(c);   // hits=3 -> confirmed, gets real id
    EXPECT_NE(r3[0], 0);

    std::vector<Det> d = {makeDet(1, 0, 10, 10)};
    auto r4 = tr.update(d);   // still matched -> same id
    EXPECT_EQ(r4[0], r3[0]);

    EXPECT_EQ(tr.track_count(), 1u);
}

// A track that disappears for > max_age frames is freed.
TEST(TrackerTest, StaleTrackIsRemoved) {
    Tracker tr(0.3f, /*max_age=*/2, /*min_hits=*/1);

    std::vector<Det> a = {makeDet(0, 0, 10, 10)};
    auto r1 = tr.update(a);   // min_hits=1 -> confirmed immediately
    EXPECT_NE(r1[0], 0);
    EXPECT_EQ(tr.track_count(), 1u);

    std::vector<Det> none;
    tr.update(none);  // time_since_update = 1 (<= max_age, survives)
    EXPECT_EQ(tr.track_count(), 1u);
    tr.update(none);  // time_since_update = 2 (<= max_age, survives)
    EXPECT_EQ(tr.track_count(), 1u);
    tr.update(none);  // time_since_update = 3 (> max_age, pruned)
    EXPECT_EQ(tr.track_count(), 0u);
}

// A new, non-overlapping detection gets a NEW id distinct from an existing track.
TEST(TrackerTest, NonOverlappingGetsNewId) {
    Tracker tr(0.3f, 30, /*min_hits=*/1);

    std::vector<Det> a = {makeDet(0, 0, 10, 10)};
    auto r1 = tr.update(a);
    const int firstId = r1[0];
    EXPECT_NE(firstId, 0);

    // Second batch: same first box plus a far-away box.
    std::vector<Det> b = {makeDet(0, 0, 10, 10), makeDet(500, 500, 10, 10)};
    auto r2 = tr.update(b);
    EXPECT_EQ(r2[0], firstId);   // first stays
    EXPECT_NE(r2[1], 0);         // new one confirmed (min_hits=1)
    EXPECT_NE(r2[1], firstId);   // and distinct
    EXPECT_EQ(tr.track_count(), 2u);
}

// Class gating: a track must NOT re-acquire an overlapping detection of a
// different class. Otherwise a departed object's lingering track poaches a new
// object of another type, fusing two identities under one id.
TEST(TrackerTest, ClassGatedAssociationSplitsByClass) {
    Tracker tr(0.3f, /*max_age=*/30, /*min_hits=*/1, /*class_gated=*/true);

    // A "person" (class 0) occupies a box and is confirmed.
    std::vector<Det> a = {makeDet(0, 0, 10, 10, /*cls=*/0)};
    const int personId = tr.update(a)[0];
    EXPECT_NE(personId, 0);

    // Next frame a "car" (class 2) sits on the SAME box. With gating it cannot
    // inherit the person's id — it must spawn a new, distinct track.
    std::vector<Det> b = {makeDet(0, 0, 10, 10, /*cls=*/2)};
    const int carId = tr.update(b)[0];
    EXPECT_NE(carId, 0);
    EXPECT_NE(carId, personId);
    EXPECT_EQ(tr.track_count(), 2u);
}

// With gating OFF, the same overlapping cross-class detection re-uses the id
// (documents the old behaviour the gate prevents).
TEST(TrackerTest, UngatedAssociationAllowsCrossClassReuse) {
    Tracker tr(0.3f, /*max_age=*/30, /*min_hits=*/1, /*class_gated=*/false);

    const int id0 = tr.update({makeDet(0, 0, 10, 10, /*cls=*/0)})[0];
    const int id1 = tr.update({makeDet(0, 0, 10, 10, /*cls=*/2)})[0];
    EXPECT_EQ(id1, id0);              // same id across classes
    EXPECT_EQ(tr.track_count(), 1u);
}

// Appearance gate: two SAME-class overlapping detections that look DIFFERENT
// (orthogonal embeddings) must not share an id — this is the ReID fix for the
// "two cars under one id" case that class gating alone can't catch.
TEST(TrackerTest, AppearanceGateSplitsLookalikeOverlap) {
    Tracker tr(0.3f, /*max_age=*/30, /*min_hits=*/1, /*class_gated=*/true,
               /*appearance_threshold=*/0.5f, /*appearance_weight=*/0.3f);

    Det a = makeDet(0, 0, 10, 10, /*cls=*/2);
    a.embedding = {1.f, 0.f, 0.f};      // e.g. a white car
    const int id0 = tr.update({a})[0];
    EXPECT_NE(id0, 0);

    Det b = makeDet(0, 0, 10, 10, /*cls=*/2);
    b.embedding = {0.f, 1.f, 0.f};      // a different-looking car, same box+class
    const int id1 = tr.update({b})[0];
    EXPECT_NE(id1, 0);
    EXPECT_NE(id1, id0);                 // appearance mismatch -> distinct id
    EXPECT_EQ(tr.track_count(), 2u);
}

// Same class, same appearance, moving box -> stays one id (gate doesn't fragment
// a real track whose colour is stable frame to frame).
TEST(TrackerTest, AppearanceGateKeepsConsistentLook) {
    Tracker tr(0.3f, 30, /*min_hits=*/1, /*class_gated=*/true,
               /*appearance_threshold=*/0.5f, /*appearance_weight=*/0.3f);

    Det a = makeDet(0, 0, 10, 10, /*cls=*/2);
    a.embedding = {1.f, 0.f, 0.f};
    const int id0 = tr.update({a})[0];

    Det b = makeDet(1, 0, 10, 10, /*cls=*/2);
    b.embedding = {0.9f, 0.1f, 0.f};    // nearly identical look
    const int id1 = tr.update({b})[0];
    EXPECT_EQ(id1, id0);
    EXPECT_EQ(tr.track_count(), 1u);
}

// OC-SORT: a moving track survives a one-frame detection gap and re-acquires the
// same id (KF coast + recovery), instead of fragmenting into a new track.
TEST(TrackerTest, SurvivesGapKeepsId) {
    Tracker tr(0.3f, /*max_age=*/5, /*min_hits=*/1, /*class_gated=*/true,
               0.f, 0.f, 0.1f, /*det_high_thresh=*/0.5f, 0.2f, 0.2f);
    const int id = tr.update({makeDet(0, 0, 10, 10, 0, 0.9f)})[0];
    EXPECT_NE(id, 0);
    tr.update({makeDet(5, 0, 10, 10, 0, 0.9f)});    // build rightward velocity
    tr.update({makeDet(10, 0, 10, 10, 0, 0.9f)});
    tr.update({});                                   // gap: object missed one frame
    auto r = tr.update({makeDet(15, 0, 10, 10, 0, 0.9f)});  // reappears down-track
    EXPECT_EQ(r[0], id);            // recovered the same identity
    EXPECT_EQ(tr.track_count(), 1u);
}

// ByteTrack: a low-confidence detection recovers an existing track (second pass)
// but a lone low-confidence detection does NOT spawn a new track.
TEST(TrackerTest, ByteTrackLowConfRecoversButDoesNotSpawn) {
    Tracker tr(0.3f, /*max_age=*/5, /*min_hits=*/1, /*class_gated=*/true,
               0.f, 0.f, 0.1f, /*det_high_thresh=*/0.5f, 0.2f, 0.2f);
    const int id = tr.update({makeDet(0, 0, 10, 10, 0, 0.9f)})[0];  // high-conf -> track
    EXPECT_NE(id, 0);

    auto r1 = tr.update({makeDet(1, 0, 10, 10, 0, /*conf=*/0.3f)});  // low-conf overlap
    EXPECT_EQ(r1[0], id);                 // recovered (stage 2), same id
    EXPECT_EQ(tr.track_count(), 1u);

    auto r2 = tr.update({makeDet(500, 500, 10, 10, 0, /*conf=*/0.3f)});  // lone low-conf
    EXPECT_EQ(r2[0], 0);                   // no track
    EXPECT_EQ(tr.track_count(), 1u);      // and did not spawn
}

// Greedy association: each detection matches at most one track.
TEST(TrackerTest, OneToOneAssociation) {
    Tracker tr(0.3f, 30, /*min_hits=*/1);

    std::vector<Det> a = {makeDet(0, 0, 10, 10), makeDet(100, 0, 10, 10)};
    tr.update(a);
    EXPECT_EQ(tr.track_count(), 2u);

    std::vector<Det> b = {makeDet(1, 0, 10, 10), makeDet(101, 0, 10, 10)};
    tr.update(b);
    EXPECT_EQ(tr.track_count(), 2u);  // no spurious extra tracks
}

// ---- Parked and passing vehicles. 25 batches a second.
namespace {
Det box(float x, float y, float w, float h) { return Det{x, y, w, h, 2, .8f, {}}; }
const Det kParked = box(1000, 100, 400, 200);

// One batch; returns the ids, 0 for a box without one.
std::vector<int> step(Tracker& t, std::vector<Det> d) { return t.update(d); }

int stand(Tracker& t, int batches) {
    int id = 0;
    for (int i = 0; i < batches; ++i) id = step(t, {kParked})[0];
    return id;
}
}  // namespace

// Passing traffic hides a parked car for seconds at a time.
TEST(ParkedCar, KeepsItsNumberWhileHidden) {
    Tracker t(0.3f, 30, 3);
    const int id = stand(t, 250);
    for (int i = 0; i < 100; ++i) step(t, {});
    EXPECT_EQ(step(t, {box(1003, 101, 398, 199)})[0], id);
}

TEST(ParkedCar, IsForgottenAfterAsLongAsItStood) {
    Tracker t(0.3f, 30, 3);
    const int id = stand(t, 100);
    for (int i = 0; i < 110; ++i) step(t, {});
    stand(t, 5);
    EXPECT_NE(stand(t, 1), id);
}

// The passing car hides it, then the parked car shows again.
TEST(ParkedCar, PassingCarDoesNotTakeItsNumber) {
    Tracker t(0.3f, 30, 3);
    const int id = stand(t, 250);
    std::set<int> passing;
    for (int i = 0; i <= 60; ++i) {
        const float x = static_cast<float>(i * 40);
        std::vector<Det> d{box(x, 120, 420, 210)};
        const bool hidden = x + 420 > 1050 && x < 1350;
        if (!hidden) d.push_back(kParked);
        const auto ids = step(t, d);
        if (ids[0]) passing.insert(ids[0]);
        if (!hidden) EXPECT_EQ(ids[1], id) << i;
    }
    EXPECT_EQ(passing.size(), 1u);
    EXPECT_FALSE(passing.count(id));
}

// The passing car is first seen when it is right in front of it.
TEST(ParkedCar, GetsItsNumberBackFromAPassingCar) {
    Tracker t(0.3f, 30, 3);
    const int id = stand(t, 250);
    int passing = 0;
    for (int i = 0; i <= 40; ++i) {
        const float x = static_cast<float>(1050 + i * 40);
        std::vector<Det> d{box(x, 120, 420, 210)};
        if (x > 1400) d.push_back(kParked);
        const auto ids = step(t, d);
        if (d.size() == 2) {
            EXPECT_EQ(ids[1], id) << i;
            if (i > 20) passing = ids[0];
        }
    }
    EXPECT_NE(passing, 0);
    EXPECT_NE(passing, id);
}

TEST(ParkedCar, HalfHiddenIsStillTheSameCar) {
    Tracker t(0.3f, 30, 3);
    const int id = stand(t, 250);
    for (int i = 0; i < 40; ++i) step(t, {});
    for (int i = 0; i < 10; ++i) EXPECT_EQ(step(t, {box(1260, 105, 140, 190)})[0], id);
    EXPECT_EQ(step(t, {kParked})[0], id);
}

TEST(ParkedCar, KeepsItsNumberWhenItDrivesOff) {
    Tracker t(0.3f, 30, 3);
    const int id = stand(t, 250);
    float x = 1000, v = 0;
    for (int i = 0; i < 80; ++i) {
        v = std::min(30.f, v + 1);
        x += v;
        EXPECT_EQ(step(t, {box(x, 100, 400, 200)})[0], id) << i;
    }
    // The next car to park there is another one.
    for (int i = 0; i < 60; ++i) step(t, {});
    EXPECT_NE(stand(t, 5), id);
}

// Few detections a second: someone who stood still walks off in big steps.
TEST(ParkedCar, SlowDetectionStillFollowsAStart) {
    Tracker t(0.3f, 30, 3);
    int id = 0;
    for (int i = 0; i < 60; ++i) id = step(t, {box(500, 100, 100, 300)})[0];
    for (int i = 1; i < 10; ++i) EXPECT_EQ(step(t, {box(500 + i * 45.f, 100, 100, 300)})[0], id) << i;
}

// The detector sometimes draws two boxes on one car.
TEST(ParkedCar, SecondBoxIsNotAnotherCar) {
    Tracker t(0.3f, 30, 3);
    const int id = stand(t, 250);
    for (int i = 0; i < 60; ++i) EXPECT_EQ(step(t, {kParked, box(1040, 104, 340, 190)})[1], 0) << i;
    for (int i = 0; i < 10; ++i) EXPECT_EQ(step(t, {kParked})[0], id);
}

// A person in front of it is not a part of it, even when classes are not kept apart.
TEST(ParkedCar, PersonInFrontIsNotTheCar) {
    Tracker t(0.3f, 30, 3, /*class_gated=*/false);
    const int id = stand(t, 250);
    int person = 0;
    for (int i = 0; i < 10; ++i) person = step(t, {Det{1150.f + i, 110, 80, 185, 0, .8f, {}}})[0];
    EXPECT_NE(person, 0);
    EXPECT_NE(person, id);
    EXPECT_EQ(step(t, {kParked})[0], id);
}

// A faint second box on the car that hides it.
TEST(ParkedCar, DoesNotJumpOntoAPassingCar) {
    Tracker t(0.3f, 30, 3, true, 0.f, 0.f, 0.1f, /*det_high_thresh=*/0.5f, 0.2f, 0.2f);
    const int id = stand(t, 250);
    for (int i = 0; i <= 60; ++i) {
        const float x = static_cast<float>(i * 40);
        std::vector<Det> d{box(x, 90, 500, 240)};
        const bool hidden = x + 500 > 1100 && x < 1300;
        d.push_back(hidden ? box(x + 4, 92, 495, 236) : kParked);
        if (hidden) d[1].confidence = .3f;
        const auto ids = step(t, d);
        if (hidden) {
            EXPECT_NE(ids[0], id) << i;
            EXPECT_NE(ids[1], id) << i;
        } else {
            EXPECT_EQ(ids[1], id) << i;
        }
    }
}

