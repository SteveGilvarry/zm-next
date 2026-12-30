// test_decode_detect.cpp - the plugin end to end without a GPU: compressed video
// in, detections out of a zm-infer stand-in, and which backend "auto" picks.
#include "infer_remote.hpp"
#include "zm/dl_compat.hpp"
#include "zm_plugin.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <unistd.h>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
}

using nlohmann::json;

namespace {

// A grey picture; from frame `moves_at` on, a bright block jumps on in it, or just sits there.
// `step` > 0: it goes on by that many pixels instead.
std::vector<std::vector<uint8_t>> clip(int w, int h, int frames, int moves_at, bool jumps = true, int block = 96, int step = 0) {
    std::vector<std::vector<uint8_t>> out;
    AVCodecContext* c = avcodec_alloc_context3(avcodec_find_encoder(AV_CODEC_ID_MPEG4));
    c->width = w;
    c->height = h;
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    c->time_base = AVRational{1, 25};
    c->max_b_frames = 0;
    c->bit_rate = 4000000;
    EXPECT_EQ(avcodec_open2(c, c->codec, nullptr), 0);
    AVFrame* f = av_frame_alloc();
    f->format = c->pix_fmt;
    f->width = w;
    f->height = h;
    av_frame_get_buffer(f, 0);
    AVPacket* pkt = av_packet_alloc();
    for (int n = 0; n < frames; ++n) {
        av_frame_make_writable(f);
        for (int p = 0; p < 3; ++p) memset(f->data[p], p ? 128 : 60, static_cast<size_t>(f->linesize[p]) * (p ? h / 2 : h));
        if (n >= moves_at)
            for (int y = 96; y < 192; ++y) memset(f->data[0] + y * f->linesize[0] + (step ? 40 + n * step : jumps ? 96 + n * block * 5 / 3 % 480 : 256), 230, static_cast<size_t>(block));
        f->pts = n;
        avcodec_send_frame(c, f);
        while (avcodec_receive_packet(c, pkt) == 0) {
            out.emplace_back(pkt->data, pkt->data + pkt->size);
            av_packet_unref(pkt);
        }
    }
    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&c);
    return out;
}

struct Host {
    std::mutex mtx;
    std::vector<json> events;
    std::string log;
    int analysed = 0;
    std::vector<std::pair<void (*)(void*, const char*), void*>> subs;

    void tell(const std::string& ev) {
        const auto all = subs;
        for (auto& [cb, user] : all)
            if (cb) cb(user, ev.c_str());
    }
    std::vector<json> of(const std::string& type) {
        std::vector<json> out;
        for (auto& e : events) if (e.value("type", "") == type) out.push_back(e);
        return out;
    }
    zm_host_api_t api() {
        zm_host_api_t a{};
        a.log = [](void* h, zm_log_level_t, const char* m) {
            auto* host = static_cast<Host*>(h);
            std::lock_guard<std::mutex> lk(host->mtx);
            host->log += std::string(m) + "\n";
        };
        a.publish_evt = [](void* h, const char* e) {
            auto* host = static_cast<Host*>(h);
            std::lock_guard<std::mutex> lk(host->mtx);
            host->events.push_back(json::parse(e));
        };
        a.on_frame = [](void*, const void*, size_t) {};
        a.frame_analysed = [](void* h) { ++static_cast<Host*>(h)->analysed; };
        a.subscribe_evt = [](void* h, void (*cb)(void*, const char*), void* user) -> void* {
            auto& subs = static_cast<Host*>(h)->subs;
            subs.emplace_back(cb, user);
            return reinterpret_cast<void*>(subs.size());
        };
        a.unsubscribe_evt = [](void* h, void* id) { static_cast<Host*>(h)->subs[reinterpret_cast<size_t>(id) - 1].first = nullptr; };
        return a;
    }
};

struct DecodeDetect : ::testing::Test {
    std::string sock = "/tmp/zm_decode_detect_" + std::to_string(::getpid()) + ".sock";
    std::atomic<int> infers{0};
    std::atomic<int> finds{2};   // the class of what is in every part of the picture: a car
    std::atomic<int> only_below{100000};   // and in how wide a part at most
    std::unique_ptr<zm::infer::InferServer> srv;
    void* lib = nullptr;
    zm_plugin_t plugin{};
    Host host;
    zm_host_api_t api{};

    void SetUp() override {
        srv = std::make_unique<zm::infer::InferServer>(
            zm::infer::InferServer::Config{sock, {}, "test", 0, nullptr},
            [](const zm::detect::ModelRef&, std::string&) { return true; },
            [this](const zm::detect::ModelRef&, const float*, const zm::detect::Letterbox& lb, float, const std::vector<int>&) {
                ++infers;
                if (lb.src_w >= only_below) return std::vector<zm::detect::Box>{};
                zm::detect::Box b;
                b.w = static_cast<float>(lb.src_w);
                b.h = static_cast<float>(lb.src_h);
                b.confidence = 0.9f;
                b.class_id = finds;
                return std::vector<zm::detect::Box>{b};
            });
        std::string err;
        ASSERT_TRUE(srv->start(err)) << err;
        lib = zm_dlopen(PLUGIN_FILE);
        ASSERT_NE(lib, nullptr) << zm_dlerror();
        reinterpret_cast<void (*)(zm_plugin_t*)>(zm_dlsym(lib, "zm_plugin_init"))(&plugin);
        api = host.api();
    }
    void TearDown() override {
        if (plugin.instance) plugin.stop(&plugin);
        if (srv) srv->stop();
        if (lib) zm_dlclose(lib);
    }
    void start(json cfg) {
        cfg["model_path"] = "/models/yolo.onnx";
        cfg["input_size"] = 64;
        cfg["decode_path"] = DECODE_FILE;
        if (!cfg.contains("max_fps")) cfg["max_fps"] = 0;   // look at every picture
        if (cfg["max_fps"].is_null()) cfg.erase("max_fps");
        ASSERT_EQ(plugin.start(&plugin, &api, &host, cfg.dump().c_str()), 0);
    }
    void metadata(int stream, int w, int h, int streams) {
        host.tell(json{{"event", "StreamMetadata"}, {"media", "video"}, {"stream_id", stream}, {"streams", streams},
                       {"codec_id", static_cast<int>(AV_CODEC_ID_MPEG4)}, {"width", w}, {"height", h}}.dump());
    }
    void feed(int stream, const std::vector<uint8_t>& pkt, uint64_t pts) {
        std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + pkt.size());
        zm_frame_hdr_t h{};
        h.stream_id = static_cast<uint32_t>(stream);
        h.hw_type = ZM_FRAME_COMPRESSED;
        h.bytes = static_cast<uint32_t>(pkt.size());
        h.pts_usec = pts;
        memcpy(buf.data(), &h, sizeof(h));
        memcpy(buf.data() + sizeof(h), pkt.data(), pkt.size());
        plugin.on_frame(&plugin, buf.data(), buf.size());
    }
    bool used_cpu() const { return host.log.find("via cpu backend") != std::string::npos; }
};

}  // namespace

TEST_F(DecodeDetect, CpuDetectsOnlyWhereSomethingMoved) {
    start({{"hw", "cpu"}, {"infer_endpoint", sock}, {"roi_motion", true}, {"motion_events", true}});
    metadata(0, 640, 360, 1);
    const auto video = clip(640, 360, 12, 6);
    for (size_t i = 0; i < video.size(); ++i) feed(0, video[i], 40000 * i);
    EXPECT_TRUE(used_cpu());
    const auto dets = host.of("detection");
    ASSERT_EQ(dets.size(), 6u) << host.log;   // the six pictures from the first change on
    EXPECT_EQ(infers, 6);                     // where the block is now, not where it was
    EXPECT_EQ(host.analysed, 12);             // the gate looked at every one
    EXPECT_EQ(host.of("motion").size(), 6u);
    EXPECT_EQ(dets[0]["frame_w"], 640);
    EXPECT_EQ(dets[0]["frame_h"], 360);
    EXPECT_EQ(dets[0]["pts_usec"], 240000);
    EXPECT_EQ(dets[0]["detections"][0]["label"], "car");
    EXPECT_LT(dets[0]["detections"][0]["bbox"][2], 640);
}

// 24 by 96 pixels in 1080p: a person some way off, and too little for the one box.
TEST_F(DecodeDetect, SeesASmallMoverOnItsOwn) {
    start({{"hw", "cpu"}, {"infer_endpoint", sock}, {"roi_motion", true}});
    metadata(0, 1920, 1080, 1);
    const auto video = clip(1920, 1080, 12, 4, true, 24);
    for (size_t i = 0; i < video.size(); ++i) feed(0, video[i], 40000 * i);
    const auto dets = host.of("detection");
    ASSERT_EQ(dets.size(), 7u) << host.log;   // it counts from the second change on
    EXPECT_EQ(infers, 7);
    EXPECT_LT(dets[0]["detections"][0]["bbox"][2], 400);
}

// The same at a picture a second: they walk 76 pixels meanwhile.
TEST_F(DecodeDetect, SeesASmallMoverAtOnePictureASecond) {
    start({{"hw", "cpu"}, {"infer_endpoint", sock}, {"roi_motion", true}, {"max_fps", nullptr}});
    metadata(0, 1920, 1080, 1);
    const auto video = clip(1920, 1080, 20, 0, true, 32, 76);
    for (size_t i = 0; i < video.size(); ++i) feed(0, video[i], 1000000 * i);
    EXPECT_GE(host.of("detection").size(), 18u) << host.log;
}

// Somebody chose how much of the whole picture must change.
TEST_F(DecodeDetect, KeepsTheOneBoxForAMinCellsOfYourOwn) {
    start({{"hw", "cpu"}, {"infer_endpoint", sock}, {"roi_motion", true}, {"motion", {{"min_cells", 81}}}});
    metadata(0, 1920, 1080, 1);
    const auto video = clip(1920, 1080, 12, 4, true, 24);
    for (size_t i = 0; i < video.size(); ++i) feed(0, video[i], 40000 * i);
    EXPECT_TRUE(host.of("detection").empty()) << host.log;
}

TEST_F(DecodeDetect, AutoUsesTheCpuForASmallStreamWithTheSharedDetector) {
    start({{"infer_endpoint", sock}, {"roi_motion", true}});
    metadata(0, 3840, 2160, 2);
    const auto video = clip(640, 360, 12, 6);
    feed(0, video[0], 0);   // the main stream; the other one has not reported yet
    EXPECT_FALSE(used_cpu());
    metadata(1, 640, 360, 2);
    for (size_t i = 0; i < video.size(); ++i) feed(1, video[i], 40000 * i);
    EXPECT_TRUE(used_cpu()) << host.log;
    EXPECT_EQ(host.of("detection").size(), 6u) << host.log;
    EXPECT_EQ(host.analysed, 12);   // the main stream's pictures don't count
}

// 40 pictures over 4 s, looked at twice a second; every one is still decoded.
TEST_F(DecodeDetect, LooksNoFasterThanTheLimit) {
    start({{"hw", "cpu"}, {"infer_endpoint", sock}, {"max_fps", 2}});
    metadata(0, 640, 360, 1);
    const auto video = clip(640, 360, 40, 1);
    for (size_t i = 0; i < video.size(); ++i) feed(0, video[i], 100000 * i);
    EXPECT_NEAR(host.analysed, 8, 1);
    EXPECT_EQ(infers, host.analysed);
    EXPECT_EQ(host.log.find("rror"), std::string::npos) << host.log;
}

// Nothing set, as on a new monitor. A camera that sends 25 a second has somebody far away
// move too little from one picture to the next.
TEST_F(DecodeDetect, LooksFiveTimesASecondUnlessYouSaySo) {
    start({{"hw", "cpu"}, {"infer_endpoint", sock}, {"max_fps", nullptr}});
    metadata(0, 640, 360, 1);
    const auto video = clip(640, 360, 50, 1);
    for (size_t i = 0; i < video.size(); ++i) feed(0, video[i], 40000 * i);
    EXPECT_NEAR(host.analysed, 10, 1);
}

// The stand-in finds the same "car" all over every picture.
TEST_F(DecodeDetect, MarksWhatStaysPut) {
    start({{"hw", "cpu"}, {"infer_endpoint", sock}, {"still_after", 1}});
    metadata(0, 640, 360, 1);
    const auto video = clip(640, 360, 40, 1);
    for (size_t i = 0; i < video.size(); ++i) feed(0, video[i], 100000 * i);
    const auto dets = host.of("detection");
    ASSERT_GE(dets.size(), 35u) << host.log;
    EXPECT_FALSE(dets.front()["detections"][0].contains("still"));
    EXPECT_EQ(dets.back()["detections"][0].value("still", false), true) << dets.back();
}

// Something is there from one picture to the next and then nothing moves any more.
TEST_F(DecodeDetect, LooksAgainAtWhatItHasSeenOnce) {
    start({{"hw", "cpu"}, {"infer_endpoint", sock}, {"roi_motion", true}, {"confirm_looks", 3}});
    metadata(0, 640, 360, 1);
    const auto video = clip(640, 360, 20, 6, false);
    for (size_t i = 0; i < video.size(); ++i) feed(0, video[i], 200000 * i);
    const auto dets = host.of("detection");
    ASSERT_EQ(dets.size(), 6u) << host.log;   // at the first picture, and at what came later
    EXPECT_EQ(infers, 6);
    for (size_t i = 0; i < 6; ++i) {
        EXPECT_EQ(dets[i]["detections"][0].value("tentative", false), true) << dets[i];   // it never moved
        EXPECT_EQ(dets[i]["detections"][0]["bbox"], dets[i / 3 * 3]["detections"][0]["bbox"]) << "it looked somewhere else";
    }
    EXPECT_EQ(dets[0]["detections"][0]["bbox"][2], 640);
    EXPECT_LT(dets[3]["detections"][0]["bbox"][2], 640);
}

// Nothing ever moves, so the gate never fires.
TEST_F(DecodeDetect, SomebodyWhoStandsThereFromTheStartCounts) {
    finds = 0;
    start({{"hw", "cpu"}, {"infer_endpoint", sock}, {"roi_motion", true}, {"confirm_looks", 3}, {"max_fps", 5}});
    metadata(0, 640, 360, 1);
    const auto video = clip(640, 360, 60, 99);
    for (size_t i = 0; i < video.size(); ++i) feed(0, video[i], 100000 * i);
    const auto dets = host.of("detection");
    ASSERT_FALSE(dets.empty()) << host.log;
    EXPECT_EQ(dets.front()["detections"][0].value("tentative", false), true);
    EXPECT_FALSE(dets.back()["detections"][0].contains("tentative")) << dets.back();
    EXPECT_NEAR(dets.back()["pts_usec"].get<double>() / 1e6, 3.1, 0.2);   // nobody looks any more after that
}

// The camera comes back with a smaller picture while somebody is unsure. Where they were is
// outside of it now, and five failures in a row end the worker.
TEST_F(DecodeDetect, ASmallerPictureStartsOver) {
    finds = 0;
    only_below = 300;   // pixels wide: where the block is, but not in all of the picture
    start({{"hw", "cpu"}, {"infer_endpoint", sock}, {"roi_motion", true}, {"confirm_looks", 3}});
    metadata(0, 640, 360, 1);
    uint64_t t = 0;
    for (const auto& pkt : clip(640, 360, 3, 2, true, 96, 180)) feed(0, pkt, t += 200000);
    ASSERT_EQ(host.of("detection").size(), 1u) << host.log;
    EXPECT_GT(host.of("detection")[0]["detections"][0]["bbox"][0], 320);
    only_below = 1000;
    for (const auto& pkt : clip(320, 180, 30, 99)) feed(0, pkt, t += 200000);
    const auto dets = host.of("detection");
    EXPECT_EQ(host.log.find("rror"), std::string::npos) << host.log;
    EXPECT_EQ(dets.back()["frame_w"], 320) << host.log;
    EXPECT_FALSE(dets.back()["detections"][0].contains("tentative")) << dets.back();   // it looked at the new picture for them
}

TEST_F(DecodeDetect, AutoKeepsTheGpuForALargeStream) {
    start({{"infer_endpoint", sock}, {"roi_motion", true}});
    metadata(0, 3840, 2160, 1);
    feed(0, clip(640, 360, 1, 1)[0], 0);
    EXPECT_FALSE(used_cpu());
}

TEST_F(DecodeDetect, AutoKeepsTheGpuWithoutTheSharedDetector) {
    start({{"roi_motion", true}});
    metadata(0, 640, 360, 1);
    feed(0, clip(640, 360, 1, 1)[0], 0);
    EXPECT_FALSE(used_cpu());
}
