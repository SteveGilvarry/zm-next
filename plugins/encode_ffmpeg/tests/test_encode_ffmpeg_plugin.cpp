// test_encode_ffmpeg_plugin.cpp - the built plugin on small pictures: what happens to
// the camera's sound, and when the encoder can't start.
#include "../../common/tests/loaded_plugin.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <climits>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
}

namespace {

using json = nlohmann::json;
constexpr uint32_t kOut = 100;

struct Encoder : LoadedPlugin {
    bool start(json extra) {
        json cfg = {{"frame_width", 64}, {"frame_height", 64}};
        cfg.update(extra);
        return load("encode_ffmpeg", cfg);
    }
    void frame(uint32_t kind, uint32_t stream, int64_t ms, size_t bytes) {
        std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + bytes, 90);
        zm_frame_hdr_t h{};
        h.stream_id = stream;
        h.hw_type = kind;
        h.bytes = static_cast<uint32_t>(bytes);
        h.pts_usec = static_cast<uint64_t>(ms * 1000);
        std::memcpy(buf.data(), &h, sizeof(h));
        plugin.on_frame(&plugin, buf.data(), buf.size());
    }
    void picture(uint32_t stream, int64_t ms) { frame(ZM_FRAME_YUV420P, stream, ms, 64 * 64 * 3 / 2); }
    void sound(uint32_t stream, int64_t ms) { frame(ZM_FRAME_COMPRESSED_AUDIO, stream, ms, 20); }
    void codec(uint32_t stream, int rate) {
        send({{"event", "StreamMetadata"}, {"media", "audio"}, {"stream_id", stream}, {"codec_id", 86018}, {"sample_rate", rate}});
    }
    // The times of the sound sent on under this stream id, in ms.
    std::vector<int64_t> sounds(uint32_t stream) const {
        std::vector<int64_t> out;
        for (const auto& h : sent)
            if (h.hw_type == ZM_FRAME_COMPRESSED_AUDIO && h.stream_id == stream) out.push_back(h.pts_usec / 1000);
        return out;
    }
    // "media rate" of each StreamMetadata published, in order.
    std::vector<std::string> announced() const {
        std::vector<std::string> out;
        for (const auto& e : published) {
            if (e.value("event", "") != "StreamMetadata") continue;
            EXPECT_EQ(e.value("stream_id", 0u), kOut);
            out.push_back(e.value("media", "") + " " + std::to_string(e.value("sample_rate", 0)));
        }
        return out;
    }
};

using Times = std::vector<int64_t>;
using Names = std::vector<std::string>;
const json kWithSound = {{"output_stream_id", kOut}, {"output_audio", true}};

// Without libx264 FFmpeg offers another encoder, and that can be one for a graphics card
// that takes no pictures from memory. The Windows build in CI has only such ones.
#define NEEDS_X264() \
    if (!avcodec_find_encoder_by_name("libx264")) GTEST_SKIP() << "FFmpeg has no libx264 here"

}  // namespace

TEST(EncodeFfmpeg, SendsTheSoundWithTheNewStream) {
    NEEDS_X264();
    Encoder e;
    ASSERT_TRUE(e.start(kWithSound));
    e.codec(0, 8000);
    e.sound(0, 0);   // before the first picture, so no recording can hold it
    e.picture(0, 10);
    e.sound(0, 20);
    e.picture(0, 50);
    e.sound(0, 60);
    EXPECT_EQ(e.sounds(kOut), (Times{20, 60}));
    EXPECT_EQ(e.sounds(0), (Times{0}));
    EXPECT_EQ(e.announced(), (Names{"audio 8000", "video 0"}));   // a store opens its file on the video's
    Times pictures;
    for (const auto& h : e.sent)
        if (h.hw_type == ZM_FRAME_COMPRESSED) pictures.push_back(h.pts_usec / 1000);
    EXPECT_EQ(pictures, (Times{10, 50}));
}

TEST(EncodeFfmpeg, ChangesNothingUnlessAsked) {
    NEEDS_X264();
    for (const json& cfg : {json{{"output_stream_id", kOut}}, json{{"output_audio", true}}, json::object()}) {
        Encoder e;
        ASSERT_TRUE(e.start(cfg));
        EXPECT_EQ(e.cb, nullptr);
        e.picture(0, 0);
        e.sound(0, 10);
        e.sound(3, 20);
        EXPECT_EQ(e.sounds(0), (Times{10}));
        EXPECT_EQ(e.sounds(3), (Times{20}));
        EXPECT_EQ(e.published.size(), 1u);   // the video's metadata
    }
}

// A camera's main and sub stream carry the same sound.
TEST(EncodeFfmpeg, TakesOnlyTheEncodedStreamsSound) {
    NEEDS_X264();
    Encoder e;
    ASSERT_TRUE(e.start(kWithSound));
    e.codec(0, 8000);
    e.codec(1, 16000);
    e.picture(1, 0);
    e.sound(0, 10);
    e.sound(1, 11);
    EXPECT_EQ(e.sounds(kOut), (Times{11}));
    EXPECT_EQ(e.sounds(0), (Times{10}));
    EXPECT_EQ(e.sounds(1), Times{});
    EXPECT_EQ(e.announced(), (Names{"audio 16000", "video 0"}));
}

TEST(EncodeFfmpeg, AnnouncesSoundThatIsKnownLate) {
    NEEDS_X264();
    Encoder e;
    ASSERT_TRUE(e.start(kWithSound));
    e.picture(0, 0);
    e.codec(0, 8000);
    e.sound(0, 10);
    EXPECT_EQ(e.announced(), (Names{"video 0", "audio 8000"}));
    EXPECT_EQ(e.sounds(kOut), (Times{10}));
}

TEST(EncodeFfmpeg, FollowsTheSoundThroughAReconnect) {
    NEEDS_X264();
    Encoder e;
    ASSERT_TRUE(e.start(kWithSound));
    e.codec(0, 8000);
    e.picture(0, 0);
    e.codec(0, 8000);   // the same camera again
    e.sound(0, 10);
    e.picture(0, 40);
    e.codec(0, 16000);  // and with another codec
    e.sound(0, 50);
    e.picture(0, 80);
    e.picture(0, 120);
    EXPECT_EQ(e.announced(), (Names{"audio 8000", "video 0", "audio 16000"}));
    EXPECT_EQ(e.sounds(kOut), (Times{10, 50}));
    std::vector<int> keys;
    for (const auto& h : e.sent)
        if (h.hw_type == ZM_FRAME_COMPRESSED) keys.push_back(h.flags & 1);
    EXPECT_EQ(keys, (std::vector<int>{1, 0, 1, 0}));   // a store starts its next file at once
}

TEST(EncodeFfmpeg, IgnoresOddEvents) {
    NEEDS_X264();
    Encoder e;
    ASSERT_TRUE(e.start(kWithSound));
    e.cb(e.user, "not json");
    e.send(json::array({1}));
    e.send({{"event", "StreamMetadata"}, {"media", "audio"}, {"stream_id", "x"}});
    e.send({{"event", 5}});
    e.picture(0, 0);
    e.sound(0, 10);
    EXPECT_EQ(e.announced(), (Names{"video 0"}));
    EXPECT_EQ(e.sounds(kOut), (Times{10}));
}

// Nobody below knows the pictures that aren't encoded, so without this a recording is
// just missing.
TEST(EncodeFfmpeg, SaysOnceThatTheEncoderDoesNotStart) {
    NEEDS_X264();
    Encoder e;
    ASSERT_TRUE(e.start({{"output_stream_id", kOut}}));
    av_max_alloc(64);   // no memory for it
    for (int i = 0; i < 5; ++i) e.picture(0, i * 40);
    av_max_alloc(INT_MAX);
    ASSERT_EQ(e.published.size(), 1u);
    EXPECT_FALSE(e.published[0].value("reason", "").empty());
    e.published[0].erase("reason");
    EXPECT_EQ(e.published[0], (json{{"type", "worker_degraded"}, {"component", "encode_ffmpeg"},
                                    {"effect", "video_not_encoded"}, {"degraded", true}}));
    EXPECT_EQ(e.forwarded, 0u);
    e.picture(0, 200);   // it tries again with each picture
    ASSERT_EQ(e.published.size(), 3u);
    EXPECT_EQ(e.published[1].value("event", ""), "StreamMetadata");
    EXPECT_EQ(e.published[2].value("degraded", true), false);
    EXPECT_EQ(e.forwarded, 1u);
}

// A hardware encoder can lose its session at any time.
TEST(EncodeFfmpeg, StartsTheEncoderAgainWhenItStopsWorking) {
    NEEDS_X264();
    Encoder e;
    ASSERT_TRUE(e.start({{"output_stream_id", kOut}, {"gop", 1000}}));
    for (int i = 0; i < 10; ++i) e.picture(0, i * 40);
    ASSERT_EQ(e.forwarded, 10u);
    av_max_alloc(64);
    for (int i = 10; i < 30; ++i) e.picture(0, i * 40);
    av_max_alloc(INT_MAX);
    ASSERT_EQ(e.published.size(), 2u) << e.log;   // the first is the StreamMetadata
    EXPECT_EQ(e.published[1].value("degraded", false), true);
    e.sent.clear();
    for (int i = 30; i < 40; ++i) e.picture(0, i * 40);
    ASSERT_EQ(e.sent.size(), 10u) << e.log;
    EXPECT_EQ(e.sent[0].flags & 1u, 1u) << "a new encoder starts with a keyframe";
    EXPECT_EQ(e.sent[0].pts_usec, 1200000u);
    ASSERT_EQ(e.published.size(), 3u) << e.log;   // no second StreamMetadata: a recording goes on
    EXPECT_EQ(e.published[2].value("degraded", true), false);
}

// Without an id of its own, the pictures go on as they came.
TEST(EncodeFfmpeg, PassesThePicturesOnWhenTheEncoderDoesNotStart) {
    Encoder e;
    ASSERT_TRUE(e.start(json::object()));
    av_max_alloc(64);
    for (int i = 0; i < 3; ++i) e.picture(0, i * 40);
    av_max_alloc(INT_MAX);
    EXPECT_EQ(e.published.size(), 1u);
    EXPECT_EQ(e.forwarded, 3u);
}
