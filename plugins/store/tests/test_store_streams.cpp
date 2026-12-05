// test_store_streams.cpp - store records one stream; a trigger from any stream
// opens the clip. The usual layout: the camera's main stream is recorded and its
// sub stream is decoded for motion, so the alarm names the sub stream.
#include <gtest/gtest.h>
#include "zm_plugin.h"
#include "zm/dl_compat.hpp"
#include <nlohmann/json.hpp>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/base64.h>
}

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

struct Packet {
    std::vector<uint8_t> data;
    bool key = false;
};
struct Clip {
    int width = 0, height = 0;
    std::string extradata_b64;
    std::vector<Packet> packets;
};

// `frames` pictures of a moving block, mpeg4, keyframe every 12, global header.
Clip encode_clip(int width, int height, int frames) {
    Clip clip{width, height, {}, {}};
    const AVCodec* enc = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    EXPECT_NE(enc, nullptr);
    if (!enc) return clip;
    AVCodecContext* c = avcodec_alloc_context3(enc);
    c->width = width;
    c->height = height;
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    c->time_base = AVRational{1, 25};
    c->gop_size = 12;
    c->max_b_frames = 0;
    c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    EXPECT_EQ(avcodec_open2(c, enc, nullptr), 0);
    if (c->extradata_size > 0) {
        std::string b64(AV_BASE64_SIZE(c->extradata_size), '\0');
        av_base64_encode(b64.data(), (int)b64.size(), c->extradata, c->extradata_size);
        b64.resize(std::strlen(b64.c_str()));
        clip.extradata_b64 = b64;
    }
    AVFrame* f = av_frame_alloc();
    f->format = c->pix_fmt;
    f->width = width;
    f->height = height;
    av_frame_get_buffer(f, 0);
    AVPacket* pkt = av_packet_alloc();
    auto drain = [&] {
        while (avcodec_receive_packet(c, pkt) == 0) {
            clip.packets.push_back({{pkt->data, pkt->data + pkt->size}, (pkt->flags & AV_PKT_FLAG_KEY) != 0});
            av_packet_unref(pkt);
        }
    };
    for (int n = 0; n < frames; ++n) {
        av_frame_make_writable(f);
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
                f->data[0][y * f->linesize[0] + x] = (x >= n && x < n + 8) ? 255 : static_cast<uint8_t>(x + y);
        for (int p = 1; p < 3; ++p)
            for (int y = 0; y < height / 2; ++y) std::memset(f->data[p] + y * f->linesize[p], 128, width / 2);
        f->pts = n;
        avcodec_send_frame(c, f);
        drain();
    }
    avcodec_send_frame(c, nullptr);
    drain();
    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&c);
    return clip;
}

// The store's event subscription, captured from subscribe_evt.
void (*g_cb)(void*, const char*) = nullptr;
void* g_user = nullptr;

void stub_log(void*, zm_log_level_t lvl, const char* msg) { printf("[%d] %s\n", lvl, msg); }
void stub_publish(void*, const char*) {}
void stub_on_frame(void*, const void*, size_t) {}
void* stub_subscribe(void*, void (*cb)(void*, const char*), void* user) {
    g_cb = cb;
    g_user = user;
    return &g_cb;
}
void stub_unsubscribe(void*, void*) { g_cb = nullptr; }

void send_event(const json& ev) {
    ASSERT_NE(g_cb, nullptr);
    const std::string s = ev.dump();
    g_cb(g_user, s.c_str());
}

json metadata(uint32_t stream, const Clip& clip) {
    return {{"event", "StreamMetadata"}, {"media", "video"},   {"stream_id", stream},
            {"codec_id", (int)AV_CODEC_ID_MPEG4}, {"width", clip.width}, {"height", clip.height},
            {"pix_fmt", (int)AV_PIX_FMT_YUV420P}, {"extradata", clip.extradata_b64}};
}

struct ClipInfo {
    fs::path path;
    unsigned streams = 0;
    int width = 0;
    int packets = 0;
};

// Every .mkv the store wrote under `root`.
std::vector<ClipInfo> clips_under(const fs::path& root) {
    std::vector<ClipInfo> out;
    if (!fs::exists(root)) return out;
    for (const auto& e : fs::recursive_directory_iterator(root)) {
        if (e.path().extension() != ".mkv") continue;
        ClipInfo info{e.path()};
        AVFormatContext* fc = nullptr;
        if (avformat_open_input(&fc, e.path().string().c_str(), nullptr, nullptr) == 0) {
            avformat_find_stream_info(fc, nullptr);
            info.streams = fc->nb_streams;
            if (fc->nb_streams > 0) info.width = fc->streams[0]->codecpar->width;
            AVPacket* p = av_packet_alloc();
            while (av_read_frame(fc, p) == 0) {
                info.packets++;
                av_packet_unref(p);
            }
            av_packet_free(&p);
            avformat_close_input(&fc);
        }
        out.push_back(info);
    }
    return out;
}

// Runs the store with `filter` over a main (stream 0, 96x64) and sub (stream 1,
// 48x32) stream, interleaved, with metadata for the sub first. Halfway through,
// motion is reported on `trigger_stream`. Returns the clips written.
std::vector<ClipInfo> run_store(const std::string& filter, uint32_t trigger_stream, const char* name) {
    const Clip main = encode_clip(96, 64, 48);
    const Clip sub = encode_clip(48, 32, 48);
    EXPECT_EQ(main.packets.size(), 48u);
    EXPECT_EQ(sub.packets.size(), 48u);
    EXPECT_FALSE(main.extradata_b64.empty());

    const fs::path root = fs::temp_directory_path() /
        ("zm_store_streams_" + std::string(name) + "_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path plugin_path =
        fs::path(TEST_CMAKE_BINARY_DIR) / "plugins" / "store" / (std::string("store") + ZM_PLUGIN_EXT);
    void* handle = zm_dlopen(plugin_path.string().c_str());
    EXPECT_NE(handle, nullptr) << zm_dlerror();
    if (!handle) return {};
    auto init_fn = (void (*)(zm_plugin_t*))zm_dlsym(handle, "zm_plugin_init");
    zm_plugin_t plugin{};
    init_fn(&plugin);
    zm_host_api_t host{};
    host.log = stub_log;
    host.publish_evt = stub_publish;
    host.on_frame = stub_on_frame;
    host.subscribe_evt = stub_subscribe;
    host.unsubscribe_evt = stub_unsubscribe;
    json cfg = {{"mode", "event"}, {"root", root.generic_string()}, {"monitor_id", 7},
                {"pre_roll_sec", 1}, {"post_roll_sec", 5}, {"max_buffer_sec", 3}};
    if (!filter.empty()) cfg["stream_filter"] = json::parse(filter);
    EXPECT_EQ(plugin.start(&plugin, &host, nullptr, cfg.dump().c_str()), 0);

    send_event(metadata(1, sub));
    send_event(metadata(0, main));
    auto feed = [&](uint32_t stream, const Packet& p, int n) {
        std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + p.data.size());
        auto* hdr = reinterpret_cast<zm_frame_hdr_t*>(buf.data());
        std::memset(hdr, 0, sizeof(zm_frame_hdr_t));
        hdr->stream_id = stream;
        hdr->hw_type = ZM_FRAME_COMPRESSED;
        hdr->bytes = static_cast<uint32_t>(p.data.size());
        hdr->flags = p.key ? 1u : 0u;
        hdr->pts_usec = static_cast<uint64_t>(n) * 40000;
        std::memcpy(buf.data() + sizeof(zm_frame_hdr_t), p.data.data(), p.data.size());
        plugin.on_frame(&plugin, buf.data(), buf.size());
    };
    for (int n = 0; n < 48; ++n) {
        if (n == 24) send_event({{"type", "motion"}, {"stream_id", trigger_stream}, {"score", 40}});
        feed(0, main.packets[n], n);
        feed(1, sub.packets[n], n);
    }
    plugin.stop(&plugin);
    zm_dlclose(handle);

    auto clips = clips_under(root);
    std::error_code ec;
    fs::remove_all(root, ec);
    return clips;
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
