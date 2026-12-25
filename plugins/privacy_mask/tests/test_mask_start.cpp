// test_mask_start.cpp - a mask that can't be drawn as configured must not start,
// and must let no picture through: a dropped region would show what it hides.
#include "zm/dl_compat.hpp"
#include "zm_plugin.h"

#include <cstring>
#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace {
int g_forwarded = 0;

struct Mask {
    void* lib = nullptr;
    zm_plugin_t plugin{};
    zm_host_api_t host{};
    int result = 0;
    explicit Mask(const std::string& cfg) {
        const std::string path = std::string(TEST_CMAKE_BINARY_DIR) + "/plugins/privacy_mask/privacy_mask" + ZM_PLUGIN_EXT;
        lib = zm_dlopen(path.c_str());
        EXPECT_NE(lib, nullptr) << zm_dlerror();
        reinterpret_cast<void (*)(zm_plugin_t*)>(zm_dlsym(lib, "zm_plugin_init"))(&plugin);
        g_forwarded = 0;
        host.log = [](void*, zm_log_level_t, const char*) {};
        host.on_frame = [](void*, const void*, size_t) { ++g_forwarded; };
        result = plugin.start(&plugin, &host, nullptr, cfg.c_str());
    }
    ~Mask() {
        plugin.stop(&plugin);
        zm_dlclose(lib);
    }
    void frame() {
        std::vector<uint8_t> f(sizeof(zm_frame_hdr_t) + 16 * 16 * 3, 200);
        zm_frame_hdr_t h{};
        h.hw_type = ZM_FRAME_RGB24;
        h.bytes = 16 * 16 * 3;
        std::memcpy(f.data(), &h, sizeof(h));
        plugin.on_frame(&plugin, f.data(), f.size());
    }
};
}  // namespace

TEST(PrivacyMaskStart, MalformedRegionsRefuseToStart) {
    for (const char* cfg : {
             R"({"regions":[[[0,0],[8,0],[8,"8"]]]})",
             R"({"regions":[[[0,0],[8,0]]]})",
             R"({"regions":[[[0,0],[8,0],[8]]]})",
             R"({"regions":[[[0,0],[8,0],[8,8]],"garden"]})",
             R"({"regions":{"x":1}})",
             R"({"regions":[[[0,0],[8,0],[8,8]]],"mode":3})",
             R"({"regions":)"}) {
        Mask m(cfg);
        EXPECT_NE(m.result, 0) << cfg;
        m.frame();
        EXPECT_EQ(g_forwarded, 0) << cfg;
    }
}

TEST(PrivacyMaskStart, GoodRegionsStart) {
    Mask m(R"({"frame_width":16,"frame_height":16,"regions":[[[0,0],[8,0],[8,8]]]})");
    EXPECT_EQ(m.result, 0);
    m.frame();
    EXPECT_EQ(g_forwarded, 1);
}
