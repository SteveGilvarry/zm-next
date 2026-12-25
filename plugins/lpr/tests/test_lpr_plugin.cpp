// lpr through its plugin entry point, as the host drives it.
#include "zm_plugin.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

extern "C" void zm_plugin_init(zm_plugin_t*);
using nlohmann::json;

namespace {
constexpr int W = 1280, H = 720;

struct Host {
    std::vector<std::pair<zm_log_level_t, std::string>> logs;
    std::vector<std::vector<uint8_t>> frames;
    std::vector<json> events;
    void (*cb)(void*, const char*) = nullptr;
    void* user = nullptr;
    zm_host_api_t api{};

    Host() {
        api.log = [](void* h, zm_log_level_t l, const char* m) { static_cast<Host*>(h)->logs.emplace_back(l, m); };
        api.publish_evt = [](void* h, const char* e) { static_cast<Host*>(h)->events.push_back(json::parse(e)); };
        api.on_frame = [](void* h, const void* b, size_t n) {
            const auto* p = static_cast<const uint8_t*>(b);
            static_cast<Host*>(h)->frames.emplace_back(p, p + n);
        };
        api.subscribe_evt = [](void* h, void (*cb)(void*, const char*), void* user) -> void* {
            static_cast<Host*>(h)->cb = cb;
            static_cast<Host*>(h)->user = user;
            return h;
        };
        api.unsubscribe_evt = [](void* h, void*) { static_cast<Host*>(h)->cb = nullptr; };
    }
    void emit(const json& e) { if (cb) cb(user, e.dump().c_str()); }
    std::vector<std::string> errors() const {
        std::vector<std::string> out;
        for (const auto& [level, text] : logs) if (level == ZM_LOG_ERROR) out.push_back(text);
        return out;
    }
    std::vector<json> of(const char* type) const {
        std::vector<json> out;
        for (const auto& e : events) if (e.value("type", std::string()) == type) out.push_back(e);
        return out;
    }
};

struct Plugin {
    zm_plugin_t p{};
    Plugin(Host& h, const json& cfg) {
        zm_plugin_init(&p);
        EXPECT_EQ(p.start(&p, &h.api, &h, cfg.dump().c_str()), 0);
    }
    ~Plugin() { stop(); }
    void stop() {
        if (p.instance) p.stop(&p);
        p.instance = nullptr;
    }
    void frame(uint64_t pts, const std::vector<uint8_t>& pixels, uint32_t type = ZM_FRAME_RGB24, uint32_t stream = 0) {
        zm_frame_hdr_t hdr{};
        hdr.stream_id = stream;
        hdr.hw_type = type;
        hdr.bytes = static_cast<uint32_t>(pixels.size());
        hdr.pts_usec = pts;
        std::vector<uint8_t> buf(sizeof hdr + pixels.size());
        std::memcpy(buf.data(), &hdr, sizeof hdr);
        if (!pixels.empty()) std::memcpy(buf.data() + sizeof hdr, pixels.data(), pixels.size());
        sent.push_back(buf);
        p.on_frame(&p, buf.data(), buf.size());
    }
    std::vector<std::vector<uint8_t>> sent;
};

// A dark car with a made-up plate, drawn from a 5x7 font.
std::vector<uint8_t> scene(int plate_x, int plate_y, int cell) {
    static const char* kGlyphs[6][7] = {
        {"#...#", "#...#", "#...#", "#####", "#...#", "#...#", "#...#"},    // H
        {"#####", "#....", "#....", "####.", "#....", "#....", "#####"},    // E
        {".###.", "#...#", "#....", "#....", "#....", "#...#", ".###."},    // C
        {"..#..", ".##..", "..#..", "..#..", "..#..", "..#..", ".###."},    // 1
        {".###.", "#...#", "....#", "..##.", ".#...", "#....", "#####"},    // 2
        {"#####", "....#", "...#.", "...#.", "..#..", "..#..", "..#.."}};   // 7
    std::vector<uint8_t> px(W * H * 3);
    const auto fill = [&](int x0, int y0, int w, int h, uint8_t r, uint8_t g, uint8_t b) {
        for (int y = std::max(0, y0); y < std::min(H, y0 + h); ++y)
            for (int x = std::max(0, x0); x < std::min(W, x0 + w); ++x) {
                uint8_t* p = &px[(y * W + x) * 3];
                p[0] = r; p[1] = g; p[2] = b;
            }
    };
    const int pw = 40 * cell, ph = 13 * cell;
    fill(0, 0, W, H, 120, 125, 120);
    fill(plate_x - 100, plate_y - 170, pw + 200, 260, 40, 50, 90);     // body
    fill(plate_x - 60, plate_y - 155, pw + 120, 70, 15, 18, 22);       // rear window
    fill(plate_x - 95, plate_y - 60, 60, 30, 190, 20, 20);             // lights
    fill(plate_x + pw + 35, plate_y - 60, 60, 30, 190, 20, 20);
    fill(plate_x - 80, plate_y + 90, 50, 40, 10, 10, 10);              // tyres
    fill(plate_x + pw + 30, plate_y + 90, 50, 40, 10, 10, 10);
    fill(plate_x, plate_y, pw, ph, 235, 235, 235);
    for (int g = 0; g < 6; ++g)
        for (int y = 0; y < 7; ++y)
            for (int x = 0; x < 5; ++x)
                if (kGlyphs[g][y][x] == '#')
                    fill(plate_x + (3 + g * 6 + x) * cell - cell / 2, plate_y + (3 + y) * cell, cell, cell, 20, 20, 60);
    return px;
}

json car_at(uint64_t pts, float x, float y, float w, float h) {
    return {{"type", "tracked_detection"}, {"stream_id", 0}, {"pts_usec", pts}, {"frame_w", W}, {"frame_h", H},
            {"detections", {{{"label", "car"}, {"confidence", .9}, {"track_id", 4}, {"bbox", {x, y, w, h}}}}}};
}

std::string models() {
    const char* dir = std::getenv("ZM_LPR_MODELS");
    return dir ? dir : "";
}
json with_models(json cfg = json::object()) {
    cfg["detector_model_path"] = models() + "/det.onnx";
    cfg["ocr_model_path"] = models() + "/ocr.onnx";
    return cfg;
}
}  // namespace

#define NEEDS_MODELS() \
    if (models().empty()) GTEST_SKIP() << "ZM_LPR_MODELS is not set"

TEST(LprPluginTest, ForwardsFramesWithoutModels) {
    Host h;
    Plugin p(h, {{"detector_model_path", "/no/such.onnx"}, {"ocr_model_path", "/no/such.onnx"}});
    h.emit({{"event", "DecodedFormat"}, {"stream_id", 0}, {"width", W}, {"height", H}});
    h.emit(car_at(1, 10, 10, 300, 200));
    p.frame(1, std::vector<uint8_t>(W * H * 3, 7));
    p.frame(2, std::vector<uint8_t>(W * H * 3 / 2, 8), ZM_FRAME_YUV420P);
    p.frame(3, {1, 2, 3}, ZM_FRAME_COMPRESSED);
    p.frame(4, {});
    EXPECT_EQ(h.frames, p.sent);
    ASSERT_EQ(h.errors().size(), 1u);
    EXPECT_NE(h.errors()[0].find("/no/such.onnx"), std::string::npos);
}

TEST(LprPluginTest, BadFormatIsReported) {
    Host h;
    Plugin p(h, with_models({{"formats", {"nope"}}}));
    p.frame(1, std::vector<uint8_t>(W * H * 3, 7));
    EXPECT_EQ(h.frames, p.sent);
    ASSERT_EQ(h.errors().size(), 1u);
    EXPECT_NE(h.errors()[0].find("nope"), std::string::npos);
}

TEST(LprPluginTest, BadConfigTypeIsReported) {
    Host h;
    Plugin p(h, {{"formats", 5}});
    p.frame(1, {1, 2, 3});
    EXPECT_EQ(h.frames, p.sent);
    EXPECT_EQ(h.errors().size(), 1u);
}

TEST(LprPluginTest, BadLineIsReported) {
    Host h;
    Plugin p(h, with_models({{"line", {{50, 0}}}}));
    p.frame(1, std::vector<uint8_t>(W * H * 3, 7));
    EXPECT_EQ(h.frames, p.sent);
    ASSERT_EQ(h.errors().size(), 1u);
    EXPECT_NE(h.errors()[0].find("line"), std::string::npos);
}

TEST(LprPluginTest, BadStreamFilterIsReported) {
    Host h;
    Plugin p(h, with_models({{"stream_filter", "0"}, {"frame_width", W}, {"frame_height", H}}));
    p.frame(1, std::vector<uint8_t>(W * H * 3, 7));
    EXPECT_EQ(h.frames, p.sent);
    EXPECT_EQ(h.errors().size(), 1u);
}

TEST(LprPluginTest, FrameOfUnknownSizePasses) {
    NEEDS_MODELS();
    Host h;
    Plugin p(h, with_models());
    for (uint64_t t = 1; t < 4; ++t) p.frame(t, std::vector<uint8_t>(1000, 7));
    EXPECT_EQ(h.frames, p.sent);
    EXPECT_EQ(h.errors().size(), 1u);   // said once
}

TEST(LprPluginTest, ReadsADrawnPlateAndNeverLogsIt) {
    NEEDS_MODELS();
    const auto dir = std::filesystem::temp_directory_path() / ("zm_lpr_plugin_log_" + std::to_string(std::random_device{}()));
    std::filesystem::remove_all(dir);
    Host h;
    Plugin p(h, with_models({{"watchlist", {"hec 127"}}, {"log_dir", dir.string()}, {"formats", {"AAA999"}}}));
    h.emit({{"event", "DecodedFormat"}, {"stream_id", 0}, {"width", W}, {"height", H}});
    for (int i = 0; i < 12; ++i) {
        const int x = 300 + 25 * i, y = 400;
        const uint64_t pts = 1000000 + 40000 * i;
        h.emit(car_at(pts, x - 100.f, y - 170.f, 360, 300));
        p.frame(pts, scene(x, y, 4));
    }
    p.stop();
    EXPECT_EQ(h.frames, p.sent);
    EXPECT_EQ(h.of("lpr").size(), 12u);
    ASSERT_EQ(h.of("plate_pass").size(), 1u);
    EXPECT_EQ(h.of("plate_pass")[0].value("plate", std::string()), "HEC127") << h.of("plate_pass")[0];
    EXPECT_EQ(h.of("plate_pass")[0]["watchlisted"], true);
    EXPECT_TRUE(std::filesystem::exists(dir / h.of("plate_pass")[0]["car_picture"].get<std::string>()));
    for (const auto& [level, text] : h.logs) {
        EXPECT_EQ(text.find("HEC"), std::string::npos) << text;
        EXPECT_EQ(text.find("127"), std::string::npos) << text;
    }
    if (!HasFailure()) std::filesystem::remove_all(dir);
}

TEST(LprPluginTest, StreamFilterLeavesOtherStreamsAlone) {
    NEEDS_MODELS();
    Host h;
    Plugin p(h, with_models({{"stream_filter", {3}}}));
    p.frame(1, std::vector<uint8_t>(1000, 7));   // stream 0: not even its size matters
    EXPECT_EQ(h.frames, p.sent);
    EXPECT_TRUE(h.errors().empty());
}
