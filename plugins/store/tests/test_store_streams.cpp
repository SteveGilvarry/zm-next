// test_store_streams.cpp - store records one stream; a trigger from any stream
// opens the clip. The usual layout: the camera's main stream is recorded and its
// sub stream is decoded for motion, so the alarm names the sub stream.
#include "store_harness.hpp"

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
    store.event(metadata(1, sub));
    store.event(metadata(0, main));
    for (int n = 0; n < 48; ++n) {
        if (n == 24) store.event({{"type", "motion"}, {"stream_id", trigger_stream}, {"score", 40}});
        store.packet(0, main.packets[n], n * 40000LL);
        store.packet(1, sub.packets[n], n * 40000LL);
    }
    store.stop();
    return clips_under(root.path);
}

}  // namespace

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

// No stream_filter: the first stream seen (the sub's metadata came first) is the
// one recorded, alone, never both streams in one track.
TEST(StoreStreams, WithoutFilterRecordsFirstStreamSeen) {
    const auto clips = run_store("", 0, "first_seen");
    ASSERT_EQ(clips.size(), 1u);
    EXPECT_EQ(clips[0].streams, 1u);
    EXPECT_EQ(clips[0].width, 48);
    // 24 frames after the trigger plus up to 1 s of pre-roll: a clip with both
    // streams would hold about twice as many.
    EXPECT_GE(clips[0].packets, 24);
    EXPECT_LE(clips[0].packets, 24 + 26);
}
