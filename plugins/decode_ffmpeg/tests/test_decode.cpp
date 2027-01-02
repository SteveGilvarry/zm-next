// test_decode.cpp - GTest for decode_ffmpeg plugin
#include <gtest/gtest.h>
#include "zm_plugin.h"
#include "zm/dl_compat.hpp"
#include <array>
#include <vector>
#include <fstream>
#include <cstring>
#include <filesystem>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
}
using namespace std::filesystem;

static std::vector<std::vector<uint8_t>> packets;
static std::atomic<int> yuv_frames{0};
static std::mutex out_mtx;
static std::map<uint32_t, std::vector<uint64_t>> frames_by_stream;   // FNV-1a hash of each decoded frame, per stream_id

static void stub_log(void*, zm_log_level_t lvl, const char* msg) { printf("[%d] %s\n", lvl, msg); }
static std::vector<std::string> published;
static void stub_publish_evt(void*, const char* json) {
    printf("Event: %s\n", json);
    published.push_back(json);
}
static void stub_on_frame(void*, const void* frame, size_t sz) {
    if (sz < sizeof(zm_frame_hdr_t)) return;
    const zm_frame_hdr_t* hdr = (const zm_frame_hdr_t*)frame;
    // Count only decoded output, not compressed frames passed through.
    if (hdr->bytes == 0 || hdr->hw_type == ZM_FRAME_COMPRESSED) return;
    yuv_frames++;
    std::lock_guard<std::mutex> lk(out_mtx);
    const auto* px = static_cast<const uint8_t*>(frame) + sizeof(zm_frame_hdr_t);
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < hdr->bytes && sizeof(zm_frame_hdr_t) + i < sz; ++i) h = (h ^ px[i]) * 1099511628211ull;
    frames_by_stream[hdr->stream_id].push_back(h);
}

// Helper: load H264 packets from file (raw stream)
static void load_packets(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) {
        std::cerr << "ERROR: Could not open H264 packet file: " << path << std::endl;
    }
    ASSERT_TRUE(f.is_open());
    std::vector<uint8_t> buf((std::istreambuf_iterator<char>(f)), {});
    // Naive split on 0x00000001 start code
    size_t i = 0;
    while (i + 4 < buf.size()) {
        if (buf[i] == 0 && buf[i+1] == 0 && buf[i+2] == 0 && buf[i+3] == 1) {
            size_t j = i + 4;
            while (j + 4 < buf.size() && !(buf[j] == 0 && buf[j+1] == 0 && buf[j+2] == 0 && buf[j+3] == 1)) j++;
            packets.emplace_back(buf.begin() + i, buf.begin() + (j < buf.size() ? j : buf.size()));
            i = j;
        } else {
            i++;
        }
    }
}

TEST(DecodeFfmpeg, DecodesSampleH264) {
    // Load plugin
    std::string binDir = TEST_CMAKE_BINARY_DIR;
    constexpr const char* PLUGIN_EXT = ZM_PLUGIN_EXT;
    path buildPath = path(binDir) / "plugins" / "decode_ffmpeg" / (std::string("decode_ffmpeg") + PLUGIN_EXT);
    path srcPath = path("plugins") / "decode_ffmpeg" / (std::string("decode_ffmpeg") + PLUGIN_EXT);
    path pluginPath;
    if (exists(buildPath)) pluginPath = buildPath;
    else if (exists(srcPath)) pluginPath = srcPath;
    else FAIL() << "Cannot find plugin at " << buildPath << " or " << srcPath;
    void* handle = zm_dlopen(pluginPath.string().c_str());
    ASSERT_NE(handle, nullptr) << zm_dlerror();
    using init_fn_t = void(*)(zm_plugin_t*);
    auto init_fn = (init_fn_t)zm_dlsym(handle, "zm_plugin_init");
    ASSERT_NE(init_fn, nullptr) << zm_dlerror();
    zm_plugin_t plugin;
    init_fn(&plugin);
    zm_host_api_t host = {0};
    host.log = stub_log;
    host.publish_evt = stub_publish_evt;
    host.on_frame = stub_on_frame;
    std::string config = "{\"threads\":1,\"scale\":\"orig\",\"hw_decode\":false}";
    int result = plugin.start(&plugin, &host, nullptr, config.c_str());
    ASSERT_EQ(result, 0);

    // Feed packets as frames (simulate zm_frame_hdr_t + payload)
    for (const auto& pkt : packets) {
        std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + pkt.size());
        zm_frame_hdr_t* hdr = reinterpret_cast<zm_frame_hdr_t*>(buf.data());
        memset(hdr, 0, sizeof(zm_frame_hdr_t));
        hdr->hw_type = ZM_FRAME_COMPRESSED;
        hdr->bytes = pkt.size();
        memcpy(buf.data() + sizeof(zm_frame_hdr_t), pkt.data(), pkt.size());
        plugin.on_frame(&plugin, buf.data(), buf.size());
    }
    ASSERT_NE(plugin.instance, nullptr);
    // Load sample packets (path injected by CMake, relative to this test's source dir)
    load_packets(TEST_DATA_DIR "/packet.h264");
    for (const auto& pkt : packets) {
        std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + pkt.size());
        zm_frame_hdr_t* hdr = reinterpret_cast<zm_frame_hdr_t*>(buf.data());
        memset(hdr, 0, sizeof(zm_frame_hdr_t));
        hdr->hw_type = ZM_FRAME_COMPRESSED;
        hdr->bytes = pkt.size();
        memcpy(buf.data() + sizeof(zm_frame_hdr_t), pkt.data(), pkt.size());
        plugin.on_frame(&plugin, buf.data(), buf.size());
    }
    plugin.stop(&plugin);
    EXPECT_GT(yuv_frames.load(), 0) << "No YUV frames decoded";
    zm_dlclose(handle);
}

// Loads the plugin, starts it with `config`, feeds each (stream_id, packet) in
// order as a compressed frame, stops it, and returns decoded frames per stream.
// `events` reach the plugin before the first packet. The first `hidden` packets are
// marked as not to be shown.
static std::map<uint32_t, std::vector<uint64_t>> decode_with(const std::string& config,
                                           const std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>>& feed,
                                           const std::vector<std::string>& events = {}, size_t hidden = 0) {
    static void (*event_cb)(void*, const char*);
    static void* event_user;
    event_cb = nullptr;
    path pluginPath = path(TEST_CMAKE_BINARY_DIR) / "plugins" / "decode_ffmpeg" /
                      (std::string("decode_ffmpeg") + ZM_PLUGIN_EXT);
    void* handle = zm_dlopen(pluginPath.string().c_str());
    EXPECT_NE(handle, nullptr) << zm_dlerror();
    if (!handle) return {};
    auto init_fn = (void (*)(zm_plugin_t*))zm_dlsym(handle, "zm_plugin_init");
    zm_plugin_t plugin{};
    init_fn(&plugin);
    zm_host_api_t host = {0};
    host.log = stub_log;
    host.publish_evt = stub_publish_evt;
    host.on_frame = stub_on_frame;
    host.subscribe_evt = [](void*, void (*cb)(void*, const char*), void* user) -> void* {
        event_cb = cb;
        event_user = user;
        return &event_cb;
    };
    host.unsubscribe_evt = [](void*, void*) { event_cb = nullptr; };
    {
        std::lock_guard<std::mutex> lk(out_mtx);
        frames_by_stream.clear();
    }
    EXPECT_EQ(plugin.start(&plugin, &host, nullptr, config.c_str()), 0);
    for (const auto& e : events)
        if (event_cb) event_cb(event_user, e.c_str());
    for (const auto& [stream, pkt] : feed) {
        const bool hide = hidden > 0 && hidden--;
        std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + pkt->size());
        auto* hdr = reinterpret_cast<zm_frame_hdr_t*>(buf.data());
        memset(hdr, 0, sizeof(zm_frame_hdr_t));
        hdr->stream_id = stream;
        hdr->flags = hide ? ZM_FLAG_HIDDEN : 0u;
        hdr->hw_type = ZM_FRAME_COMPRESSED;
        hdr->bytes = static_cast<uint32_t>(pkt->size());
        memcpy(buf.data() + sizeof(zm_frame_hdr_t), pkt->data(), pkt->size());
        plugin.on_frame(&plugin, buf.data(), buf.size());
    }
    plugin.stop(&plugin);
    zm_dlclose(handle);
    std::lock_guard<std::mutex> lk(out_mtx);
    return frames_by_stream;
}

// Encodes `frames` pictures of a moving pattern with FFmpeg's built-in mpeg4
// encoder (one keyframe per 12, P-frames between, no B-frames). `seed` changes
// the background so two clips never share a picture.
static std::vector<std::vector<uint8_t>> encode_clip(int seed, int frames) {
    std::vector<std::vector<uint8_t>> out;
    const AVCodec* enc = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    EXPECT_NE(enc, nullptr);
    if (!enc) return out;
    AVCodecContext* c = avcodec_alloc_context3(enc);
    c->width = 64;
    c->height = 48;
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    c->time_base = AVRational{1, 25};
    c->gop_size = 12;
    c->max_b_frames = 0;
    EXPECT_EQ(avcodec_open2(c, enc, nullptr), 0);
    AVFrame* f = av_frame_alloc();
    f->format = c->pix_fmt;
    f->width = c->width;
    f->height = c->height;
    av_frame_get_buffer(f, 0);
    AVPacket* pkt = av_packet_alloc();
    auto drain = [&] {
        while (avcodec_receive_packet(c, pkt) == 0) {
            out.emplace_back(pkt->data, pkt->data + pkt->size);
            av_packet_unref(pkt);
        }
    };
    for (int n = 0; n < frames; ++n) {
        av_frame_make_writable(f);
        for (int y = 0; y < c->height; ++y)
            for (int x = 0; x < c->width; ++x)
            {
                // A static gradient (different per seed) with a small block moving
                // across it: most macroblocks are skipped, so P-frames lean on the
                // previous picture.
                const bool block = x >= 2 * n && x < 2 * n + 8 && y >= 16 && y < 24;
                f->data[0][y * f->linesize[0] + x] =
                    block ? 255 : static_cast<uint8_t>(seed ? 200 - 2 * x - y : 30 + 2 * x + y);
            }
        for (int p = 1; p < 3; ++p)
            for (int y = 0; y < c->height / 2; ++y)
                for (int x = 0; x < c->width / 2; ++x)
                    f->data[p][y * f->linesize[p] + x] = static_cast<uint8_t>(128 + seed * 20 * p);
        f->pts = n;
        avcodec_send_frame(c, f);
        drain();
    }
    avcodec_send_frame(c, nullptr);
    drain();
    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&c);
    return out;
}

// A capture can emit several streams (a camera's main and sub stream). One node
// decodes one of them: fed through one decoder, each stream's P-frames would be
// decoded against the other's pictures, and the children (motion) would compare
// frames from different streams. stream_filter picks the stream; without it the
// first stream seen is the one.
TEST(DecodeFfmpeg, DecodesOneStreamPerNode) {
    const auto clip0 = encode_clip(0, 24);
    const auto clip1 = encode_clip(1, 24);
    ASSERT_EQ(clip0.size(), 24u);
    ASSERT_EQ(clip1.size(), 24u);
    const std::string config = R"({"threads":1,"codec":"mpeg4","output_format":"yuv420p")";

    std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>> feed0, feed1, interleaved;
    for (size_t i = 0; i < clip0.size(); ++i) {
        feed0.push_back({0, &clip0[i]});
        feed1.push_back({1, &clip1[i]});
        interleaved.push_back({0, &clip0[i]});
        interleaved.push_back({1, &clip1[i]});
    }
    const auto alone0 = decode_with(config + "}", feed0);
    const auto alone1 = decode_with(config + "}", feed1);
    ASSERT_TRUE(alone0.count(0) && alone1.count(1));
    ASSERT_GE(alone0.at(0).size(), 20u);
    ASSERT_NE(alone0.at(0), alone1.at(1));

    // No stream_filter: stream 0 arrives first, so only stream 0 is decoded, and
    // its pictures match decoding it alone.
    const auto first = decode_with(config + "}", interleaved);
    EXPECT_EQ(first.count(1), 0u);
    ASSERT_TRUE(first.count(0));
    EXPECT_EQ(first.at(0), alone0.at(0)) << "stream 0 pictures differ when interleaved with stream 1";

    // stream_filter [1]: the sub stream only.
    const auto only1 = decode_with(config + R"(,"stream_filter":[1]})", interleaved);
    EXPECT_EQ(only1.count(0), 0u);
    ASSERT_TRUE(only1.count(1));
    EXPECT_EQ(only1.at(1), alone1.at(1)) << "stream 1 pictures differ when interleaved with stream 0";

    // A filter naming two streams (rejected at configure; a pipeline file skips
    // that) decodes the first one listed.
    const auto two = decode_with(config + R"(,"stream_filter":[1,0]})", interleaved);
    EXPECT_EQ(two.count(0), 0u);
    ASSERT_TRUE(two.count(1));
    EXPECT_EQ(two.at(1), alone1.at(1));

    // The capture says how large its streams are: the smallest is decoded, though
    // stream 0 arrives first, unless stream_filter names another.
    const std::vector<std::string> sizes = {
        R"({"event":"StreamMetadata","media":"video","stream_id":0,"streams":2,"codec_id":12,"width":3840,"height":2160})",
        R"({"event":"StreamMetadata","media":"video","stream_id":1,"streams":2,"codec_id":12,"width":64,"height":48})"};
    const auto smallest = decode_with(config + "}", interleaved, sizes);
    EXPECT_EQ(smallest.count(0), 0u);
    ASSERT_TRUE(smallest.count(1));
    EXPECT_EQ(smallest.at(1), alone1.at(1));
    const auto named = decode_with(config + R"(,"stream_filter":[0]})", interleaved, sizes);
    EXPECT_EQ(named.count(1), 0u);
    ASSERT_TRUE(named.count(0));
    EXPECT_EQ(named.at(0), alone0.at(0));
}

// Decoder threads hold pictures back. A recording must not lose its last ones.
TEST(DecodeFfmpeg, FlushOnStopSendsTheLastPictures) {
    const auto clip = encode_clip(0, 24);
    std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>> feed;
    for (const auto& p : clip) feed.push_back({0, &p});
    const std::string config = R"({"threads":4,"codec":"mpeg4","stream_filter":[0])";
    const auto all = decode_with(config + R"(,"flush_on_stop":true})", feed);
    ASSERT_TRUE(all.count(0));
    EXPECT_EQ(all.at(0).size(), 24u);
    EXPECT_LT(decode_with(config + "}", feed).at(0).size(), 24u);
}

// A file cut without encoding keeps the pictures from before the cut, because later ones need them.
TEST(DecodeFfmpeg, HiddenPacketsAreDecodedButNotShown) {
    const auto clip = encode_clip(0, 24);
    std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>> feed;
    for (const auto& p : clip) feed.push_back({0, &p});
    const std::string config = R"({"threads":1,"codec":"mpeg4","stream_filter":[0],"flush_on_stop":true})";
    const auto all = decode_with(config, feed).at(0), shown = decode_with(config, feed, {}, 5).at(0);
    ASSERT_EQ(all.size(), 24u);
    EXPECT_EQ(shown, std::vector<uint64_t>(all.begin() + 5, all.end()));
}

// The size a node hands on can stay the same while the recording's changes.
TEST(DecodeFfmpeg, SaysTheSizeBeforeScaling) {
    const auto clip = encode_clip(0, 3);
    published.clear();
    decode_with(R"({"threads":1,"codec":"mpeg4","stream_filter":[0],"flush_on_stop":true,"scale":"32x32"})",
                {{0, &clip[0]}, {0, &clip[1]}});
    ASSERT_EQ(published.size(), 1u);
    EXPECT_NE(published[0].find(R"("width":32,"height":32)"), std::string::npos) << published[0];
    EXPECT_NE(published[0].find(R"("source_width":64,"source_height":48,"turned":false)"), std::string::npos) << published[0];
}

// With gpu_output and no hardware decoder, the consumer gets the decoder's own
// picture, valid during the call, instead of a copy. Always 8-bit 4:2:0, which is
// what the CPU detector reads.
static std::vector<zm_gpu_frame_t> pictures;
static std::vector<std::array<int, 3>> picture_info;   // format, width, height of the AVFrame
static void keep_picture(void*, const void* frame, size_t sz) {
    const auto* hdr = static_cast<const zm_frame_hdr_t*>(frame);
    if (hdr->hw_type != ZM_HW_CPU || sz < sizeof(zm_frame_hdr_t) + sizeof(zm_gpu_frame_t)) return;
    zm_gpu_frame_t g;
    memcpy(&g, static_cast<const uint8_t*>(frame) + sizeof(zm_frame_hdr_t), sizeof(g));
    const auto* f = reinterpret_cast<const AVFrame*>(g.av_frame);
    pictures.push_back(g);
    picture_info.push_back({f->format, f->width, f->height});
}

static void picture_test(const char* codec, AVPixelFormat fmt, int expect_fmt) {
    pictures.clear();
    picture_info.clear();
    const AVCodec* enc = avcodec_find_encoder_by_name(codec);
    ASSERT_NE(enc, nullptr);
    AVCodecContext* c = avcodec_alloc_context3(enc);
    c->width = 64;
    c->height = 48;
    c->pix_fmt = fmt;
    c->time_base = AVRational{1, 25};
    c->max_b_frames = 0;
    c->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL;
    ASSERT_EQ(avcodec_open2(c, enc, nullptr), 0);
    AVFrame* f = av_frame_alloc();
    f->format = fmt;
    f->width = 64;
    f->height = 48;
    ASSERT_EQ(av_frame_get_buffer(f, 0), 0);
    for (int p = 0; p < 3; ++p) memset(f->data[p], 128, static_cast<size_t>(f->linesize[p]) * (p ? 24 : 48));
    AVPacket* pkt = av_packet_alloc();

    path so = path(TEST_CMAKE_BINARY_DIR) / "plugins" / "decode_ffmpeg" / (std::string("decode_ffmpeg") + ZM_PLUGIN_EXT);
    void* handle = zm_dlopen(so.string().c_str());
    ASSERT_NE(handle, nullptr) << zm_dlerror();
    zm_plugin_t plugin{};
    ((void (*)(zm_plugin_t*))zm_dlsym(handle, "zm_plugin_init"))(&plugin);
    zm_host_api_t host = {0};
    host.log = stub_log;
    host.publish_evt = stub_publish_evt;
    host.on_frame = keep_picture;
    const std::string cfg = std::string(R"({"threads":1,"hwaccel":"none","gpu_output":true,"codec":")") + codec + "\"}";
    ASSERT_EQ(plugin.start(&plugin, &host, nullptr, cfg.c_str()), 0);
    for (int n = 0; n < 4; ++n) {
        f->pts = n;
        avcodec_send_frame(c, f);
        while (avcodec_receive_packet(c, pkt) == 0) {
            std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + pkt->size);
            zm_frame_hdr_t h{};
            h.hw_type = ZM_FRAME_COMPRESSED;
            h.bytes = static_cast<uint32_t>(pkt->size);
            memcpy(buf.data(), &h, sizeof(h));
            memcpy(buf.data() + sizeof(h), pkt->data, pkt->size);
            plugin.on_frame(&plugin, buf.data(), buf.size());
            av_packet_unref(pkt);
        }
    }
    plugin.stop(&plugin);
    zm_dlclose(handle);
    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&c);
    ASSERT_GE(pictures.size(), 3u);
    for (size_t i = 0; i < pictures.size(); ++i) {
        EXPECT_EQ(pictures[i].width, 64u);
        EXPECT_EQ(pictures[i].height, 48u);
        EXPECT_NE(pictures[i].plane_ptr[2], 0u);
        EXPECT_EQ(static_cast<int>(pictures[i].pix_fmt), expect_fmt);
        EXPECT_EQ(picture_info[i], (std::array<int, 3>{expect_fmt, 64, 48}));
    }
}

TEST(DecodeFfmpeg, SoftwarePictureIsHandedOverWithoutACopy) { picture_test("mpeg4", AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV420P); }
TEST(DecodeFfmpeg, OtherPictureFormatsAreConvertedFirst) { picture_test("mjpeg", AV_PIX_FMT_YUVJ422P, AV_PIX_FMT_YUV420P); }

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
