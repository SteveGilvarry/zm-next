#include "zm/alarm_cause.hpp"

#include <gtest/gtest.h>

using json = nlohmann::json;
using zm::CauseSummary;

TEST(AlarmCause, ObjectCauseListsLabelsOnceInOrder) {
    CauseSummary s;
    s.add(json::parse(R"({"type":"detection","detections":[
        {"label":"person","confidence":0.71,"zones":["yard"]},
        {"label":"dog","confidence":0.9},
        {"label":"person","confidence":0.5,"zones":["drive","yard"]}]})"));
    EXPECT_EQ(s.cause(), "Object:person, dog");
    EXPECT_EQ(s.labels(), (std::vector<std::string>{"person", "dog"}));
    EXPECT_EQ(s.zones(), (std::vector<std::string>{"yard", "drive"}));
    EXPECT_EQ(s.max_score(), 90);
    EXPECT_EQ(s.triggers(), 1u);
}

TEST(AlarmCause, KindsAccumulateAcrossAClip) {
    CauseSummary s;
    s.add(json::parse(R"({"type":"motion","score":12})"));
    s.add(json::parse(R"({"type":"detection","detections":[{"label":"car","confidence":0.6}]})"));
    s.add(json::parse(R"({"type":"motion"})"));
    s.add(json::parse(R"({"type":"tracked_detection","detections":[{"label":"person","confidence":0.8}]})"));
    EXPECT_EQ(s.cause(), "Motion, Object:car, person");
    EXPECT_EQ(s.max_score(), 80);
    EXPECT_EQ(s.triggers(), 4u);
}

TEST(AlarmCause, OtherTypesAndForced) {
    CauseSummary s;
    s.add(json::parse(R"({"type":"audio_event"})"));
    s.add(json::parse(R"({"type":"linecross"})"));
    s.add(json::parse(R"({"type":"detection","detections":[]})"));   // nothing labelled
    s.add_forced("Forced Web", 200);
    EXPECT_EQ(s.cause(), "Audio, linecross, Detection, Forced Web");
    EXPECT_EQ(s.max_score(), 200);
}

TEST(AlarmCause, IgnoresWhatIsNotATrigger) {
    CauseSummary s;
    s.add(json::parse(R"({"event":"EventClip"})"));
    s.add(json::parse(R"([1,2])"));
    EXPECT_TRUE(s.empty());
    EXPECT_EQ(s.cause(), "");
    EXPECT_EQ(s.max_score(), 0);
}

TEST(AlarmCause, ClearStartsOver) {
    CauseSummary s;
    s.add(json::parse(R"({"type":"motion","score":300})"));
    EXPECT_EQ(s.max_score(), 255);   // clamped
    s.clear();
    EXPECT_TRUE(s.empty());
}

TEST(AlarmCause, StillObjectsAreNotATrigger) {
    const auto ev = [](const char* s) { return json::parse(s); };
    EXPECT_TRUE(zm::nothing_moved(ev(R"({"type":"detection","detections":[{"label":"car","still":true}]})")));
    EXPECT_FALSE(zm::nothing_moved(ev(R"({"type":"detection","detections":[{"label":"car","still":true},{"label":"person"}]})")));
    EXPECT_FALSE(zm::nothing_moved(ev(R"({"type":"detection","detections":[{"label":"car"}]})")));
    EXPECT_FALSE(zm::nothing_moved(ev(R"({"type":"detection","detections":[]})")));
    EXPECT_FALSE(zm::nothing_moved(ev(R"({"type":"detection"})")));
    EXPECT_FALSE(zm::nothing_moved(ev(R"({"type":"motion","detections":[{"label":"car","still":true}]})")));
    EXPECT_FALSE(zm::nothing_moved(ev(R"({"type":"detection","detections":[{"label":"car","still":"yes"},3]})")));
}

TEST(AlarmCause, TentativeObjectsAreNotATrigger) {
    const auto ev = [](const char* s) { return json::parse(s); };
    EXPECT_TRUE(zm::nothing_moved(ev(R"({"type":"detection","detections":[{"label":"person","tentative":true}]})")));
    EXPECT_TRUE(zm::nothing_moved(ev(R"({"type":"tracked_detection","detections":[{"label":"person","tentative":true},{"label":"car","still":true}]})")));
    EXPECT_TRUE(zm::nothing_moved(ev(R"({"type":"segmentation","objects":[{"label":"person","tentative":true}]})")));
    EXPECT_FALSE(zm::nothing_moved(ev(R"({"type":"segmentation","objects":[{"label":"person"}]})")));
    // One that isn't sure yet doesn't hide the one beside it.
    const json both = ev(R"({"type":"detection","detections":[{"label":"dog","confidence":0.9,"tentative":true},{"label":"person","confidence":0.6}]})");
    EXPECT_FALSE(zm::nothing_moved(both));
    CauseSummary s;
    s.add(both);
    EXPECT_EQ(s.cause(), "Object:person");
    EXPECT_EQ(s.max_score(), 60);
}

TEST(AlarmCause, StillObjectsAreLeftOutOfTheCause) {
    CauseSummary s;
    s.add(json::parse(R"({"type":"detection","detections":[{"label":"car","confidence":0.9,"still":true,"zones":["road"]},
                         {"label":"person","confidence":0.6}]})"));
    EXPECT_EQ(s.cause(), "Object:person");
    EXPECT_EQ(s.max_score(), 60);
    EXPECT_TRUE(s.zones().empty());
}
