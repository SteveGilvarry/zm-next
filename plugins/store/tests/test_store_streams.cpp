// test_store_streams.cpp - store records one stream; a trigger from any stream
// opens the clip. The usual layout: the camera's main stream is recorded and its
// sub stream is decoded for motion, so the alarm names the sub stream.
#include "store_harness.hpp"

#include <map>

using namespace store_test;

namespace {

// Runs the store with `filter` over a main (stream 0, 96x64) and sub (stream 1,
// 48x32) stream, interleaved, with metadata for the sub first. Halfway through,
// motion is reported on `trigger_stream`. Returns the clips written.
std::vector<ClipInfo> run_store(const std::string& filter, uint32_t trigger_stream, const char* name) {
    const Clip main = encode_clip(96, 64, 48);
    const Clip sub = encode_clip(48, 32, 48);
    EXPECT_EQ(main.packets.size(), 48u);
    EXPECT_EQ(sub.packets.size(), 48u);
    EXPECT_FALSE(main.extradata_b64.empty());

    TempRoot root(name);
    json cfg = {{"mode", "event"}, {"root", root.path.generic_string()}, {"monitor_id", 7},
                {"pre_roll_sec", 1}, {"post_roll_sec", 5}, {"max_buffer_sec", 3}};
    if (!filter.empty()) cfg["stream_filter"] = json::parse(filter);
    StoreNode store(cfg);
    store.event(metadata(1, sub, 2));
    store.event(metadata(0, main, 2));
    for (int n = 0; n < 48; ++n) {
        if (n == 24) store.event({{"type", "motion"}, {"stream_id", trigger_stream}, {"score", 40}});
        store.packet(0, main.packets[n], n * 40000LL);
        store.packet(1, sub.packets[n], n * 40000LL);
    }
    store.stop();
    return clips_under(root.path);
}

// Two seconds of picture and sound. Halfway through an audio_event triggers, and half a
// second later the camera changes its sound codec. Returns the files written.
std::vector<ClipInfo> run_with_sound(json cfg, const char* name) {
    const Clip video = encode_clip(96, 64, 48);
    TempRoot root(name);
    cfg.update({{"root", root.path.generic_string()}, {"monitor_id", 7}, {"post_roll_sec", 5}});
    StoreNode store(cfg);
    store.event(sound_metadata(0));
    store.event(metadata(0, video));
    for (int n = 0; n < 48; ++n) {
        if (n == 24) store.event({{"type", "audio_event"}, {"stream_id", 0}, {"label", "Dog"}});
        if (n == 36) store.event(sound_metadata(0, 16000));
        store.packet(0, video.packets[n], n * 40000LL);
        store.sound(0, n * 40000LL + 1000);
    }
    store.stop();
    EXPECT_TRUE(store.errors.empty());
    return clips_under(root.path);
}

}  // namespace

TEST(StoreStreams, RecordsTheSoundToo) {
    for (const char* mode : {"event", "continuous"}) {
        const auto clips = run_with_sound({{"mode", mode}}, "sound");
        ASSERT_EQ(clips.size(), 2u) << mode;   // the new codec needs a new file
        for (const auto& c : clips) EXPECT_EQ(c.streams, 2u) << mode;
    }
}

TEST(StoreStreams, LeavesTheSoundOutWhenAsked) {
    for (const char* mode : {"event", "continuous"}) {
        const auto clips = run_with_sound({{"mode", mode}, {"record_audio", false}}, "no_sound");
        ASSERT_EQ(clips.size(), 1u) << mode;   // the sound still triggers, and its codec doesn't matter
        EXPECT_EQ(clips[0].streams, 1u) << mode;
        EXPECT_EQ(clips[0].width, 96) << mode;
        EXPECT_EQ(clips[0].packets, static_cast<int>(clips[0].pts_ms.size())) << mode;
        EXPECT_GE(clips[0].packets, 24) << mode;
    }
}

// The file starts before what triggered it. zm-api needs to know by how much, or the
// event's times are wrong by that.
TEST(StoreStreams, SaysHowMuchOfTheClipCameBefore) {
    const Clip video = encode_clip(96, 64, 72);   // a keyframe every 12 pictures
    TempRoot root("came_before");
    StoreNode store({{"mode", "event"}, {"root", root.path.generic_string()}, {"monitor_id", 7},
                     {"pre_roll_sec", 1}, {"post_roll_sec", 5}, {"max_buffer_sec", 3}});
    store.event(metadata(0, video));
    for (int n = 0; n < 72; ++n) {
        if (n == 50) store.event({{"type", "motion"}, {"stream_id", 0}, {"score", 40}});
        store.packet(0, video.packets[n], n * 40000LL);
    }
    store.stop();
    const auto clips = clips_under(root.path);
    ASSERT_EQ(clips.size(), 1u);
    ASSERT_EQ(store.named("RecordingOpening").size(), 1u);
    const json opening = store.named("RecordingOpening")[0];
    ASSERT_TRUE(opening.contains("pre_roll_sec")) << opening;
    // The last picture is number 71 and the newest at the trigger was 49.
    const int before = clips[0].packets - (71 - 49) - 1;
    EXPECT_GE(before, 25);
    EXPECT_NEAR(opening["pre_roll_sec"].get<double>(), before * 0.04, 0.001);
}

TEST(StoreStreams, NothingCameBeforeAContinuousClip) {
    const Clip video = encode_clip(96, 64, 24);
    TempRoot root("continuous_start");
    StoreNode store({{"root", root.path.generic_string()}, {"monitor_id", 7}});
    store.event(metadata(0, video));
    for (int n = 0; n < 24; ++n) store.packet(0, video.packets[n], n * 40000LL);
    store.stop();
    ASSERT_EQ(store.named("RecordingOpening").size(), 1u);
    EXPECT_EQ(store.named("RecordingOpening")[0].value("pre_roll_sec", -1.0), 0.0);
}

// stream_filter [0]: motion found on the sub stream records the main stream.
TEST(StoreStreams, TriggerOnSubStreamRecordsMainStream) {
    const auto clips = run_store("[0]", 1, "sub_trigger");
    ASSERT_EQ(clips.size(), 1u);
    EXPECT_EQ(clips[0].streams, 1u);
    EXPECT_EQ(clips[0].width, 96) << "the clip should hold the main stream";
    EXPECT_GE(clips[0].packets, 24);
    EXPECT_NE(clips[0].path.filename().string().find("event-Monitor-7-0-"), std::string::npos)
        << clips[0].path;
}

// No stream_filter: the largest stream is recorded, though the sub's metadata
// came first, and alone, never both streams in one track.
TEST(StoreStreams, WithoutFilterRecordsTheLargestStream) {
    const auto clips = run_store("", 0, "largest");
    ASSERT_EQ(clips.size(), 1u);
    EXPECT_EQ(clips[0].streams, 1u);
    EXPECT_EQ(clips[0].width, 96);
    // 24 frames after the trigger plus up to 1 s of pre-roll: a clip with both
    // streams would hold about twice as many.
    EXPECT_GE(clips[0].packets, 24);
    EXPECT_LE(clips[0].packets, 24 + 26);
}

// The main stream is up first. What it sends while the other stream is still
// connecting is recorded too, from its opening keyframe.
TEST(StoreStreams, NothingIsLostWhileTheOtherStreamConnects) {
    const Clip main = encode_clip(96, 64, 48);
    const Clip sub = encode_clip(48, 32, 48);
    TempRoot root("held");
    StoreNode store({{"root", root.path.generic_string()}, {"monitor_id", 7}});
    store.event(metadata(0, main, 2));
    for (int n = 0; n < 48; ++n) {
        if (n == 20) store.event(metadata(1, sub, 2));
        store.packet(0, main.packets[n], n * 40000LL);
        if (n >= 20) store.packet(1, sub.packets[n - 20], n * 40000LL);
    }
    store.stop();
    const auto clips = clips_under(root.path);
    ASSERT_EQ(clips.size(), 1u);
    EXPECT_EQ(clips[0].width, 96);
    EXPECT_EQ(clips[0].packets, 48);
}

// A larger stream that turns up late is recorded from then on, in its own file.
TEST(StoreStreams, MovesToALargerStreamThatComesLater) {
    const Clip main = encode_clip(96, 64, 24);
    const Clip sub = encode_clip(48, 32, 48);
    TempRoot root("late");
    StoreNode store({{"root", root.path.generic_string()}, {"monitor_id", 7}});
    store.event(metadata(1, sub, 1));
    for (int n = 0; n < 48; ++n) {
        if (n == 24) store.event(metadata(0, main, 2));
        store.packet(1, sub.packets[n], n * 40000LL);
        if (n >= 24) store.packet(0, main.packets[n - 24], n * 40000LL);
    }
    store.stop();
    std::map<int, int> packets_by_width;
    for (const auto& c : clips_under(root.path)) packets_by_width[c.width] += c.packets;
    EXPECT_EQ(packets_by_width, (std::map<int, int>{{48, 24}, {96, 24}}));
}
