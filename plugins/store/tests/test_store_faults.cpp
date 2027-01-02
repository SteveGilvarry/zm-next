// test_store_faults.cpp - the recorder keeps recording, and says so when it
// can't: camera reconnects, B-frames, a full disk, a changed picture size.
#include "store_harness.hpp"
#include <fstream>
#if !defined(_WIN32)
#include <csignal>
#include <sys/resource.h>
#endif

using namespace store_test;

namespace {

constexpr int64_t kFrame = 40000;   // 25 fps, in microseconds

json continuous(const TempRoot& root, int max_secs) {
    return {{"mode", "continuous"}, {"root", root.path.generic_string()}, {"monitor_id", 7}, {"max_secs", max_secs}};
}

int total_packets(const std::vector<ClipInfo>& clips) {
    int n = 0;
    for (const auto& c : clips) n += c.packets;
    return n;
}

}  // namespace

// A camera that reconnects may start its clock again from zero.
TEST(StoreFaults, KeepsRecordingWhenTimestampsRestart) {
    const Clip clip = encode_clip(96, 64, 48);
    TempRoot root("restart");
    StoreNode store(continuous(root, 2));
    store.event(metadata(0, clip));
    for (int n = 0; n < 96; ++n) store.packet(0, clip.packets[n % 48], 100000000 + n * kFrame);
    for (int n = 0; n < 192; ++n) store.packet(0, clip.packets[n % 48], n * kFrame);
    store.stop();

    const auto clips = clips_under(root.path);
    EXPECT_EQ(total_packets(clips), 96 + 192);
    EXPECT_GE(clips.size(), 5u) << "about 11 s of video in 2 s segments";
    EXPECT_TRUE(store.errors.empty()) << store.errors.front();
}

// A long outage ends the segment, so its length is the time that was recorded.
TEST(StoreFaults, LongGapStartsANewSegment) {
    const Clip clip = encode_clip(96, 64, 48);
    TempRoot root("gap");
    StoreNode store(continuous(root, 300));
    store.event(metadata(0, clip));
    for (int n = 0; n < 48; ++n) store.packet(0, clip.packets[n], n * kFrame);
    for (int n = 0; n < 48; ++n) store.packet(0, clip.packets[n], 120000000 + n * kFrame);
    store.stop();

    const auto saved = store.named("EventClip");
    ASSERT_EQ(saved.size(), 2u);
    EXPECT_LT(saved[0]["duration"].get<double>(), 3.0);
    EXPECT_LT(saved[1]["duration"].get<double>(), 3.0);
}

// A recording made on motion has such pauses, and a copy of it is one file.
TEST(StoreFaults, LongGapStaysInOneSegmentWhenAllowed) {
    const Clip clip = encode_clip(96, 64, 48);
    TempRoot root("allowed-gap");
    auto cfg = continuous(root, 300);
    cfg["max_gap_secs"] = 200;
    StoreNode store(cfg);
    store.event(metadata(0, clip));
    for (int n = 0; n < 48; ++n) store.packet(0, clip.packets[n], n * kFrame);
    for (int n = 0; n < 48; ++n) store.packet(0, clip.packets[n], 120000000 + n * kFrame);
    store.stop();
    ASSERT_EQ(store.named("EventClip").size(), 1u);
}

TEST(StoreFaults, RecordsBFramesWithTheirOwnTimestamps) {
    const Clip clip = encode_clip(96, 64, 48, /*b_frames=*/2);
    ASSERT_EQ(clip.packets.size(), 48u);
    bool reordered = false;
    for (size_t i = 1; i < clip.packets.size(); ++i) reordered |= clip.packets[i].pts < clip.packets[i - 1].pts;
    ASSERT_TRUE(reordered) << "the encoder made no B-frames";

    TempRoot root("bframes");
    StoreNode store(continuous(root, 300));
    store.event(metadata(0, clip));
    for (const auto& p : clip.packets) store.packet(0, p, p.pts * kFrame);
    store.stop();

    EXPECT_TRUE(store.errors.empty()) << store.errors.front();
    const auto clips = clips_under(root.path);
    ASSERT_EQ(clips.size(), 1u);
    ASSERT_EQ(clips[0].pts_ms.size(), 48u);
    for (size_t i = 0; i < 48; ++i) EXPECT_EQ(clips[0].pts_ms[i], clip.packets[i].pts * 40) << "packet " << i;
}

#if !defined(_WIN32)
// A write limit stands in for a full disk: the kernel refuses the same writes.
TEST(StoreFaults, FullDiskIsReportedAndRecordingResumes) {
    const Clip clip = encode_clip(320, 240, 48);
    TempRoot root("full");
    StoreNode store(continuous(root, 300));
    store.event(metadata(0, clip));

    std::signal(SIGXFSZ, SIG_IGN);
    rlimit before{};
    ASSERT_EQ(getrlimit(RLIMIT_FSIZE, &before), 0);
    rlimit tight = before;
    tight.rlim_cur = 48 * 1024;
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &tight), 0);
    int n = 0;
    for (; n < 480; ++n) store.packet(0, clip.packets[n % 48], n * kFrame);
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &before), 0);

    const auto failed = store.named("EventClip");
    ASSERT_GE(failed.size(), 1u) << "the broken clip was never closed";
    EXPECT_TRUE(failed[0].contains("error")) << failed[0].dump();
    EXPECT_LE(failed.size(), 4u) << "one clip per retry, a few seconds apart";

    const size_t opened = store.named("RecordingOpening").size();
    for (int i = 0; i < 480; ++i, ++n) store.packet(0, clip.packets[n % 48], n * kFrame);
    store.stop();
    EXPECT_GT(store.named("RecordingOpening").size(), opened) << "did not start again once writes worked";
    EXPECT_FALSE(store.named("EventClip").back().contains("error"));
    EXPECT_GE(store.named("EventClip").back()["frames"].get<int>(), 300);
}
#endif

// zm-api answers each clip token with its event's path, so no two nodes in a
// worker may use the same one.
TEST(StoreFaults, TwoNodesNeverShareAClipToken) {
    const Clip clip = encode_clip(96, 64, 12);
    TempRoot root("tokens");
    StoreNode a(continuous(root, 300)), b(continuous(root, 300));
    for (StoreNode* s : {&a, &b}) {
        s->event(metadata(0, clip));
        s->packet(0, clip.packets[0], 0);
    }
    ASSERT_EQ(a.named("RecordingOpening").size(), 1u);
    ASSERT_EQ(b.named("RecordingOpening").size(), 1u);
    EXPECT_NE(a.named("RecordingOpening")[0]["clip_token"], b.named("RecordingOpening")[0]["clip_token"]);
}

// A file's header holds one picture size, so a new size needs a new file.
TEST(StoreFaults, ChangedPictureSizeStartsANewSegment) {
    const Clip big = encode_clip(96, 64, 48), small = encode_clip(48, 32, 48);
    TempRoot root("size");
    StoreNode store(continuous(root, 300));
    store.event(metadata(0, big));
    for (int n = 0; n < 48; ++n) store.packet(0, big.packets[n], n * kFrame);
    store.event(metadata(0, small));
    for (int n = 0; n < 48; ++n) store.packet(0, small.packets[n], (48 + n) * kFrame);
    store.stop();

    auto clips = clips_under(root.path);
    ASSERT_EQ(clips.size(), 2u);
    std::sort(clips.begin(), clips.end(), [](const auto& x, const auto& y) { return x.width > y.width; });
    EXPECT_EQ(clips[0].width, 96);
    EXPECT_EQ(clips[0].packets, 48);
    EXPECT_EQ(clips[1].width, 48);
    EXPECT_EQ(clips[1].packets, 48);
}

// A malformed command from the socket must not throw through the event bus.
TEST(StoreFaults, IgnoresBadlyTypedCommands) {
    TempRoot root("badcmd");
    StoreNode store(continuous(root, 300));
    EXPECT_NO_THROW(store.event({{"cmd", "assign_recording"}, {"clip_token", 5}, {"event_id", "x"}}));
    EXPECT_NO_THROW(store.event({{"event", 3}, {"type", "motion"}}));
}

#if !defined(_WIN32)   // Windows can't rename an open file, so the clip stays where it is
// zm-api names the file; the directory store used until then goes.
TEST(StoreFaults, LeavesNoEmptyDirectoryWhenTheClipMoves) {
    const Clip clip = encode_clip(96, 64, 48);
    TempRoot root("moved");
    StoreNode store(continuous(root, 300));
    store.event(metadata(0, clip));
    for (int n = 0; n < 48; ++n) {
        store.packet(0, clip.packets[n], n * kFrame);
        if (n == 12)
            store.event({{"cmd", "assign_recording"}, {"clip_token", store.named("RecordingOpening").at(0)["clip_token"]},
                         {"event_id", 5}, {"dir", (root.path / "7" / "5").string()}, {"video_name", "5.mkv"}});
    }
    store.stop();
    const auto clips = clips_under(root.path);
    ASSERT_EQ(clips.size(), 1u);
    EXPECT_EQ(clips[0].path.filename(), "5.mkv");
    EXPECT_EQ(clips[0].packets, 48);
    for (const auto& e : fs::recursive_directory_iterator(root.path))
        EXPECT_FALSE(e.is_directory() && fs::is_empty(e.path())) << e.path();
}
#endif

// A parked car seen because something else moved is no reason to record, nor is
// something the detector isn't sure of.
class StoreMarked : public ::testing::TestWithParam<const char*> {};
INSTANTIATE_TEST_SUITE_P(Marks, StoreMarked, ::testing::Values("still", "tentative"));
TEST_P(StoreMarked, ObjectsDoNotStartAClip) {
    const Clip clip = encode_clip(96, 64, 48);
    TempRoot root(GetParam());
    StoreNode store({{"mode", "event"}, {"root", root.path.generic_string()}, {"monitor_id", 7}});
    store.event(metadata(0, clip));
    for (int n = 0; n < 24; ++n) store.packet(0, clip.packets[n], n * kFrame);
    json car = {{"label", "car"}, {"confidence", 0.9}, {GetParam(), true}};
    store.event({{"type", "detection"}, {"detections", {car}}});
    EXPECT_TRUE(store.named("RecordingOpening").empty());
    car.erase(GetParam());
    store.event({{"type", "detection"}, {"detections", {car}}});
    EXPECT_EQ(store.named("RecordingOpening").size(), 1u);
}

// The media directory can't be created: say so, and don't retry on every keyframe.
TEST(StoreFaults, UnwritableRootIsReported) {
    const Clip clip = encode_clip(96, 64, 48);
    TempRoot root("noroot");
    { std::ofstream(root.path) << "a file where the directory should be"; }
    StoreNode store(continuous(root, 300));
    store.event(metadata(0, clip));
    for (int n = 0; n < 240; ++n) store.packet(0, clip.packets[n % 48], n * kFrame);   // 9.6 s
    std::vector<json> failed;
    for (const auto& e : store.published)
        if (e.value("type", std::string()) == "recording_failed") failed.push_back(e);
    ASSERT_GE(failed.size(), 1u);
    EXPECT_LE(failed.size(), 2u);
    EXPECT_FALSE(failed[0]["error"].get<std::string>().empty());
}

// An alarm that is still running when the camera reconnects keeps being recorded.
TEST(StoreFaults, EventClipContinuesAfterReconnect) {
    const Clip clip = encode_clip(96, 64, 48);
    TempRoot root("event");
    StoreNode store({{"mode", "event"}, {"root", root.path.generic_string()}, {"monitor_id", 7},
                     {"pre_roll_sec", 1}, {"post_roll_sec", 5}, {"max_buffer_sec", 3}});
    store.event(metadata(0, clip));
    for (int n = 0; n < 48; ++n) store.packet(0, clip.packets[n], 900000000 + n * kFrame);
    store.event({{"type", "motion"}, {"stream_id", 0}, {"score", 40}});
    for (int n = 48; n < 96; ++n) store.packet(0, clip.packets[n % 48], 900000000 + n * kFrame);
    for (int n = 0; n < 192; ++n) store.packet(0, clip.packets[n % 48], n * kFrame);
    store.stop();

    const auto saved = store.named("EventClip");
    ASSERT_EQ(saved.size(), 2u);
    EXPECT_EQ(saved[1]["cause"], "motion");
    EXPECT_EQ(saved[1]["alarm_cause"], saved[0]["alarm_cause"]);
    // 5 s of post-roll, about 2 s of it before the reconnect.
    EXPECT_NEAR(saved[1]["duration"].get<double>(), 3.0, 0.3);
}

// A stream that took a while to connect does not start near zero, and an alarm on
// the camera's other stream may come before its first picture.
TEST(StoreFaults, AlarmBeforeTheFirstPictureOfALateStreamIsRecorded) {
    const Clip clip = encode_clip(96, 64, 48);
    TempRoot root("late");
    StoreNode store({{"mode", "event"}, {"root", root.path.generic_string()}, {"monitor_id", 7},
                     {"stream_filter", {0}}, {"pre_roll_sec", 1}, {"post_roll_sec", 5}, {"max_buffer_sec", 3}});
    store.event(metadata(0, clip, 2));
    store.event({{"type", "motion"}, {"stream_id", 1}, {"score", 40}});
    for (int n = 0; n < 192; ++n) store.packet(0, clip.packets[n % 48], 30000000 + n * kFrame);
    store.stop();

    const auto saved = store.named("EventClip");
    ASSERT_EQ(saved.size(), 1u);
    EXPECT_NEAR(saved[0]["duration"].get<double>(), 5.0, 0.3);
}
