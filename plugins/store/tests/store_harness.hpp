#pragma once
// store_harness.hpp - encodes small clips and drives the real store plugin with
// them, so the tests can look at the files it wrote and the events it published.
#include <gtest/gtest.h>
#include "zm_plugin.h"
#include "zm/dl_compat.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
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

namespace store_test {

struct Packet {
    std::vector<uint8_t> data;
    bool key = false;
    int64_t pts = 0;   // frame number, in display order
};
struct Clip {
    int width = 0, height = 0;
    std::string extradata_b64;
    std::vector<Packet> packets;
};

// `frames` pictures of a moving block, mpeg4, keyframe every 12, global header.
// Packets are in decode order, as a camera sends them.
inline Clip encode_clip(int width, int height, int frames, int b_frames = 0) {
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
    c->max_b_frames = b_frames;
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
            clip.packets.push_back({{pkt->data, pkt->data + pkt->size}, (pkt->flags & AV_PKT_FLAG_KEY) != 0, pkt->pts});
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

// `streams`: how many the camera sends.
inline json metadata(uint32_t stream, const Clip& clip, int streams = 1) {
    return {{"event", "StreamMetadata"}, {"media", "video"},   {"stream_id", stream}, {"streams", streams},
            {"codec_id", (int)AV_CODEC_ID_MPEG4}, {"width", clip.width}, {"height", clip.height},
            {"pix_fmt", (int)AV_PIX_FMT_YUV420P}, {"extradata", clip.extradata_b64}};
}

inline json sound_metadata(uint32_t stream, int rate = 8000) {
    return {{"event", "StreamMetadata"}, {"media", "audio"}, {"stream_id", stream},
            {"codec_id", (int)AV_CODEC_ID_PCM_ALAW}, {"sample_rate", rate}, {"channels", 1}};
}

struct ClipInfo {
    fs::path path;
    unsigned streams = 0;
    int width = 0;
    int packets = 0;
    std::vector<int64_t> pts_ms;   // of the first stream, in file order
};

// Every .mkv the store wrote under `root`.
inline std::vector<ClipInfo> clips_under(const fs::path& root) {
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
                if (p->stream_index == 0)
                    info.pts_ms.push_back(av_rescale_q(p->pts, fc->streams[0]->time_base, AVRational{1, 1000}));
                av_packet_unref(p);
            }
            av_packet_free(&p);
            avformat_close_input(&fc);
        }
        out.push_back(info);
    }
    return out;
}


// One store node with its own host: events go in with event(), packets with
// packet(), and what it published or logged can be read back.
class StoreNode {
public:
    std::vector<json> published;
    std::vector<std::string> errors;

    explicit StoreNode(const json& cfg) {
        const fs::path lib =
            fs::path(TEST_CMAKE_BINARY_DIR) / "plugins" / "store" / (std::string("store") + ZM_PLUGIN_EXT);
        handle_ = zm_dlopen(lib.string().c_str());
        EXPECT_NE(handle_, nullptr) << zm_dlerror();
        if (!handle_) return;
        auto init = (void (*)(zm_plugin_t*))zm_dlsym(handle_, "zm_plugin_init");
        init(&plugin_);
        host_.log = [](void* c, zm_log_level_t lvl, const char* m) {
            if (lvl == ZM_LOG_ERROR) static_cast<StoreNode*>(c)->errors.push_back(m);
        };
        host_.publish_evt = [](void* c, const char* j) {
            static_cast<StoreNode*>(c)->published.push_back(json::parse(j));
        };
        host_.on_frame = [](void*, const void*, size_t) {};
        host_.subscribe_evt = [](void* c, void (*cb)(void*, const char*), void* user) -> void* {
            static_cast<StoreNode*>(c)->cb_ = cb;
            static_cast<StoreNode*>(c)->user_ = user;
            return c;
        };
        host_.unsubscribe_evt = [](void* c, void*) { static_cast<StoreNode*>(c)->cb_ = nullptr; };
        EXPECT_EQ(plugin_.start(&plugin_, &host_, this, cfg.dump().c_str()), 0);
        started_ = true;
    }
    ~StoreNode() {
        stop();
        if (handle_) zm_dlclose(handle_);
    }
    void stop() {
        if (started_) plugin_.stop(&plugin_);
        started_ = false;
    }
    void event(const json& ev) {
        ASSERT_NE(cb_, nullptr);
        cb_(user_, ev.dump().c_str());
    }
    void sound(uint32_t stream, int64_t pts_usec) { packet(stream, {std::vector<uint8_t>(320, 0xd5), true, 0}, pts_usec, ZM_FRAME_COMPRESSED_AUDIO); }
    void packet(uint32_t stream, const Packet& p, int64_t pts_usec, uint32_t kind = ZM_FRAME_COMPRESSED) {
        std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + p.data.size());
        zm_frame_hdr_t hdr{};
        hdr.stream_id = stream;
        hdr.hw_type = kind;
        hdr.bytes = static_cast<uint32_t>(p.data.size());
        hdr.flags = p.key ? 1u : 0u;
        hdr.pts_usec = static_cast<uint64_t>(pts_usec);
        std::memcpy(buf.data(), &hdr, sizeof(hdr));
        std::memcpy(buf.data() + sizeof(hdr), p.data.data(), p.data.size());
        plugin_.on_frame(&plugin_, buf.data(), buf.size());
    }
    std::vector<json> named(const std::string& event) const {
        std::vector<json> out;
        for (const auto& e : published)
            if (e.value("event", std::string()) == event) out.push_back(e);
        return out;
    }

private:
    void* handle_ = nullptr;
    zm_plugin_t plugin_{};
    zm_host_api_t host_{};
    void (*cb_)(void*, const char*) = nullptr;
    void* user_ = nullptr;
    bool started_ = false;
};

// A directory removed when the test ends.
struct TempRoot {
    fs::path path;
    explicit TempRoot(const std::string& name)
        : path(fs::temp_directory_path() / ("zm_store_" + name + "_" +
               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {}
    ~TempRoot() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

}  // namespace store_test
