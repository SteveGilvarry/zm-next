// test_mask_plan.cpp - a recording masked by a plan: every frame is covered as
// the plan says, and whole when the plan does not know it.
#include "zm/dl_compat.hpp"
#include "zm_plugin.h"

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace {
constexpr int kW = 16, kH = 16;
std::vector<uint8_t> g_out;

std::string write_plan(const std::string& text) {
    static std::atomic<int> n{0};
    const auto file = std::filesystem::temp_directory_path() /
                      ("zm_mask_plan_" + std::to_string(reinterpret_cast<uintptr_t>(&n)) + "_" + std::to_string(n++) + ".json");
    std::ofstream(file) << text;
    return file.string();
}

struct Mask {
    void* lib = nullptr;
    zm_plugin_t plugin{};
    zm_host_api_t host{};
    std::string file;
    int result = 0;
    explicit Mask(const std::string& plan, const std::string& more = "") : file(write_plan(plan)) {
        const std::string path = std::string(TEST_CMAKE_BINARY_DIR) + "/plugins/privacy_mask/privacy_mask" + ZM_PLUGIN_EXT;
        lib = zm_dlopen(path.c_str());
        EXPECT_NE(lib, nullptr) << zm_dlerror();
        reinterpret_cast<void (*)(zm_plugin_t*)>(zm_dlsym(lib, "zm_plugin_init"))(&plugin);
        host.log = [](void*, zm_log_level_t, const char*) {};
        host.on_frame = [](void*, const void* buf, size_t size) {
            const auto* p = static_cast<const uint8_t*>(buf);
            g_out.assign(p + sizeof(zm_frame_hdr_t), p + size);
        };
        const std::string cfg = "{\"frame_width\":16,\"frame_height\":16,\"plan\":\"" +
                                std::filesystem::path(file).generic_string() + "\"" + more + "}";
        result = plugin.start(&plugin, &host, nullptr, cfg.c_str());
    }
    ~Mask() {
        plugin.stop(&plugin);
        zm_dlclose(lib);
        std::filesystem::remove(file);
    }
    // Sends a picture of value 200 at `pts` and returns the luma plane that came out.
    std::vector<uint8_t> frame(uint64_t pts) {
        const size_t bytes = kW * kH * 3 / 2;
        std::vector<uint8_t> f(sizeof(zm_frame_hdr_t) + bytes, 200);
        zm_frame_hdr_t h{};
        h.hw_type = ZM_FRAME_YUV420P;
        h.bytes = bytes;
        h.pts_usec = pts;
        std::memcpy(f.data(), &h, sizeof(h));
        g_out.clear();
        plugin.on_frame(&plugin, f.data(), f.size());
        g_out.resize(g_out.empty() ? 0 : kW * kH);
        return g_out;
    }
};

int covered(const std::vector<uint8_t>& luma) {
    int n = 0;
    for (const uint8_t v : luma) n += v == 0;
    return n;
}
}  // namespace

TEST(MaskPlan, CoversTheBoxesOfEachFrame) {
    // Planned on a picture twice the size.
    Mask m(R"({"frame_w":32,"frame_h":32,"frames":[
        {"pts_usec":0,"boxes":[]},
        {"pts_usec":40,"boxes":[[8,8,8,8],[24,24,20,20]]}]})");
    ASSERT_EQ(m.result, 0);
    EXPECT_EQ(covered(m.frame(0)), 0);
    const auto luma = m.frame(40);
    ASSERT_EQ(luma.size(), static_cast<size_t>(kW * kH));
    EXPECT_EQ(covered(luma), 16 + 16);
    EXPECT_EQ(luma[4 * kW + 4], 0);
    EXPECT_EQ(luma[3 * kW + 4], 200);
}

TEST(MaskPlan, AFrameThePlanDoesNotKnowIsCoveredWhole) {
    Mask m(R"({"frame_w":16,"frame_h":16,"frames":[{"pts_usec":0,"boxes":[]},{"pts_usec":80,"all":true}]})",
           R"(,"mode":"pixelate")");
    ASSERT_EQ(m.result, 0);
    EXPECT_EQ(covered(m.frame(40)), kW * kH);
    EXPECT_EQ(covered(m.frame(80)), kW * kH);
}

TEST(MaskPlan, TwoFramesOfOneTimeGetBothTheirBoxes) {
    Mask m(R"({"frame_w":16,"frame_h":16,"frames":[{"pts_usec":0,"boxes":[[0,0,2,2]]},{"pts_usec":0,"boxes":[[8,8,2,2]]}]})");
    EXPECT_EQ(covered(m.frame(0)), 8);
}

TEST(MaskPlan, FixedRegionsStayCovered) {
    Mask m(R"({"frame_w":16,"frame_h":16,"frames":[{"pts_usec":0,"boxes":[]}]})",
           R"(,"units":"percent","regions":[[[0,0],[50,0],[50,50],[0,50]]])");
    EXPECT_EQ(covered(m.frame(0)), 64);
}

TEST(MaskPlan, FixedRegionsAreBlackWhateverTheMode) {
    Mask m(R"({"frame_w":16,"frame_h":16,"frames":[{"pts_usec":0,"boxes":[[8,8,8,8]]}]})",
           R"(,"mode":"pixelate","blur_size":4,"units":"percent","regions":[[[0,0],[50,0],[50,50],[0,50]]])");
    const auto luma = m.frame(0);
    EXPECT_EQ(luma[0], 0);
    EXPECT_EQ(luma[12 * kW + 12], 200) << "a box is pixelated";
}

TEST(MaskPlan, ABadPlanRefusesToStart) {
    for (const char* plan : {"", "{", R"({"frames":[]})", R"({"frame_w":16,"frame_h":0,"frames":[]})",
                             R"({"frame_w":16,"frame_h":16,"frames":[{"pts_usec":0}]})",
                             R"({"frame_w":16,"frame_h":16,"frames":[{"pts_usec":0,"boxes":[[1,2,3]]}]})",
                             R"({"frame_w":16,"frame_h":16,"frames":[{"boxes":[]}]})"}) {
        Mask m(plan);
        EXPECT_NE(m.result, 0) << plan;
        EXPECT_TRUE(m.frame(0).empty()) << plan;
    }
}
