#include <gtest/gtest.h>
#include "zm/PluginManager.hpp"
#include "zm/WorkerLink.hpp"
#include "zm_plugin.h"
#include "zm/dl_compat.hpp"
#include <chrono>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace zm;
using namespace std::filesystem;

#define PLUGIN_EXT ZM_PLUGIN_EXT

TEST(PluginManagerTest, LoadHelloPlugin) {
    PluginManager pm;
    // Construct path to hello plugin in build tree
    path pluginPath = path(TEST_CMAKE_BINARY_DIR) / "plugins" / "hello" / (std::string("hello") + PLUGIN_EXT);
    ASSERT_TRUE(exists(pluginPath)) << "Plugin not found at " << pluginPath;

    PluginConfig pcfg;
    pcfg.path = pluginPath.string();
    pcfg.config_json = "{}";
    std::vector<PluginConfig> pipeline = {pcfg};
    ASSERT_TRUE(pm.loadPipeline(pipeline));
    EXPECT_EQ(pm.pluginCount(), 1);

    void* handle = pm.getHandle(0);
    ASSERT_NE(handle, nullptr);
    using init_fn_t = void(*)(zm_plugin_t*);
    auto init_fn = (init_fn_t)zm_dlsym(handle, "zm_plugin_init");
    ASSERT_NE(init_fn, nullptr) << zm_dlerror();

    zm_plugin_t plugin;
    init_fn(&plugin);
    EXPECT_EQ(plugin.type, ZM_PLUGIN_OUTPUT);
    ASSERT_NE(plugin.instance, nullptr);

    // Test start/on_frame/stop
    zm_host_api_t host = {0};
    plugin.start(&plugin, &host, nullptr, "{}");
    // call on_frame twice
    std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t));
    plugin.on_frame(&plugin, buf.data(), buf.size());
    plugin.on_frame(&plugin, buf.data(), buf.size());
    plugin.stop(&plugin);

    // instance is int* counter
    int* counter = static_cast<int*>(plugin.instance);
    EXPECT_EQ(*counter, 2);

    // cleanup
    using cleanup_fn_t = void(*)(zm_plugin_t*);
    auto cleanup_fn = (cleanup_fn_t)zm_dlsym(handle, "cleanup_plugin");
    ASSERT_NE(cleanup_fn, nullptr);
    cleanup_fn(&plugin);
}

namespace {
PluginConfig fixture(const std::string& kind, const std::string& cfg, std::vector<int> children = {}) {
    PluginConfig c;
    c.path = std::string(FIXTURE_DIR) + "/fixture_" + kind + PLUGIN_EXT;
    c.config_json = cfg;
    c.children = std::move(children);
    return c;
}
int count(PluginManager& pm, size_t i, const char* what) {
    return reinterpret_cast<int (*)()>(zm_dlsym(pm.getHandle(i), what))();
}
const char* kFails = R"({"start_result":-1})";
}  // namespace

// A plugin built for another ABI would read the host's structs wrongly. It is
// turned away when it loads, whoever named it.
TEST(PluginManagerTest, RefusesAPluginBuiltForAnotherAbi) {
    PluginManager pm;
    std::string error;
    EXPECT_FALSE(pm.loadPipeline({fixture("input", "{}", {1}), fixture("bad_abi", "{}")}, &error));
    EXPECT_NE(error.find("fixture_bad_abi"), std::string::npos) << error;
    EXPECT_NE(error.find("plugin ABI 99, this zm-next has " + std::to_string(ZM_PLUGIN_ABI_VERSION)),
              std::string::npos) << error;
    EXPECT_EQ(pm.pluginCount(), 0u) << "nothing of a refused pipeline stays loaded";
}

TEST(PluginManagerTest, LoadErrorNamesTheLibrary) {
    PluginManager pm;
    std::string error;
    PluginConfig gone;
    gone.path = std::string(FIXTURE_DIR) + "/no_such_plugin" + PLUGIN_EXT;
    EXPECT_FALSE(pm.loadPipeline({gone}, &error));
    EXPECT_NE(error.find("no_such_plugin"), std::string::npos) << error;
    EXPECT_NE(error.find("could not be loaded"), std::string::npos) << error;
}

TEST(PluginManagerTest, StartFailsWhenTheInputDoes) {
    PluginManager pm;
    ASSERT_TRUE(pm.loadPipeline({fixture("input", kFails, {1}), fixture("store", "{}")}));
    std::string error;
    EXPECT_FALSE(pm.startAll(&error));
    EXPECT_NE(error.find("fixture_input"), std::string::npos) << error;
    pm.stopAll();
}

TEST(PluginManagerTest, StartFailsWhenTheRecorderDoes) {
    PluginManager pm;
    ASSERT_TRUE(pm.loadPipeline({fixture("input", "{}", {1}), fixture("store", kFails)}));
    std::string error;
    EXPECT_FALSE(pm.startAll(&error));
    EXPECT_NE(error.find("fixture_store"), std::string::npos) << error;
    pm.stopAll();
}

// A privacy mask that didn't start sits between the camera and the recorder.
TEST(PluginManagerTest, StartFailsWhenAStageBeforeTheRecorderDoes) {
    PluginManager pm;
    ASSERT_TRUE(pm.loadPipeline({fixture("input", "{}", {1}), fixture("process", kFails, {2}), fixture("store", "{}")}));
    std::string error;
    EXPECT_FALSE(pm.startAll(&error));
    EXPECT_NE(error.find("fixture_process"), std::string::npos) << error;
    pm.stopAll();
}

TEST(PluginManagerTest, RecordingRunsWithoutAFailedSideStage) {
    PluginManager pm;
    ASSERT_TRUE(pm.loadPipeline({fixture("input", R"({"frames":5})", {1, 2}), fixture("store", "{}"),
                                 fixture("process", kFails)}));
    std::string error;
    EXPECT_TRUE(pm.startAll(&error)) << error;
    EXPECT_EQ(pm.failedPlugins(), std::vector<std::string>{"fixture_process"});
    for (int i = 0; i < 200 && count(pm, 1, "fixture_frames") < 5; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT_EQ(count(pm, 1, "fixture_frames"), 5);
    EXPECT_EQ(count(pm, 2, "fixture_frames"), 0) << "a stage that didn't start got frames";
    pm.stopAll();
    EXPECT_EQ(count(pm, 1, "fixture_stops"), 1);
    EXPECT_EQ(count(pm, 2, "fixture_stops"), 0) << "a stage that didn't start was stopped";
}

TEST(PluginManagerTest, CountsCapturedAndAnalysedFrames) {
    WorkerLink link(1, "unused.sock");
    PluginManager pm;
    pm.setWorkerLink(&link);
    ASSERT_TRUE(pm.loadPipeline({fixture("input", R"({"frames":5})", {1}), fixture("process", "{}")}));
    ASSERT_TRUE(pm.startAll());
    for (int i = 0; i < 200 && count(pm, 1, "fixture_frames") < 5; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    pm.stopAll();
    const auto r = link.frameRates().take(1, 0);
    EXPECT_DOUBLE_EQ(r.capture, 5);
    EXPECT_DOUBLE_EQ(r.analysis, 5);
}

// Offline every frame is worked off, a stage's last output still reaches the
// stages below it, and the caller learns which frames each stage checked.
TEST(PluginManagerTest, OfflineLosesNoFrameAndSaysWhichWereChecked) {
    PluginManager pm;
    std::mutex mutex;
    std::vector<uint64_t> checked;
    int seen = 0;
    pm.setOffline([&](size_t stage, const zm_frame_hdr_t&) {
                      std::lock_guard<std::mutex> lock(mutex);
                      seen += stage == 1;
                  },
                  [&](size_t stage, const zm_frame_hdr_t& hdr) {
                      std::lock_guard<std::mutex> lock(mutex);
                      if (stage == 1) checked.push_back(hdr.pts_usec);
                  });
    auto slow = fixture("process", R"({"flush":3,"sleep_ms":1})", {2});
    slow.queue_depth = 1;
    ASSERT_TRUE(pm.loadPipeline({fixture("input", R"({"frames":300})", {1}), slow, fixture("store", "{}")}));
    ASSERT_TRUE(pm.startAll());
    pm.stopAll();
    EXPECT_EQ(count(pm, 1, "fixture_frames"), 300);
    EXPECT_EQ(count(pm, 2, "fixture_frames"), 3) << "what a stage sends as it stops was lost";
    EXPECT_EQ(seen, 300);
    ASSERT_EQ(checked.size(), 300u);
    EXPECT_EQ(checked.front(), 0u);
    EXPECT_EQ(checked.back(), 299u);
}

// Every plugin that looks for motion counts the pictures it looks at, moving or not.
class MotionPlugin : public ::testing::TestWithParam<const char*> {};
TEST_P(MotionPlugin, CountsThePicturesItLooksAt) {
    const std::string kind = GetParam();
    const path file = path(TEST_CMAKE_BINARY_DIR) / "plugins" / kind / (kind + PLUGIN_EXT);
    if (!exists(file)) GTEST_SKIP() << kind << " isn't built here";
    void* lib = zm_dlopen(file.string().c_str());
    ASSERT_NE(lib, nullptr) << zm_dlerror();
    zm_plugin_t plugin{};
    reinterpret_cast<void (*)(zm_plugin_t*)>(zm_dlsym(lib, "zm_plugin_init"))(&plugin);
    int analysed = 0;
    zm_host_api_t host{};
    host.log = [](void*, zm_log_level_t, const char*) {};
    host.publish_evt = [](void*, const char*) {};
    host.on_frame = [](void*, const void*, size_t) {};
    host.frame_analysed = [](void* n) { ++*static_cast<int*>(n); };
    ASSERT_EQ(plugin.start(&plugin, &host, &analysed, R"({"frame_width":64,"frame_height":48})"), 0);
    std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + 64 * 48, 100);
    zm_frame_hdr_t hdr{};
    hdr.bytes = 64 * 48;
    for (uint32_t type : {ZM_FRAME_GRAYSCALE, ZM_FRAME_GRAYSCALE, ZM_FRAME_COMPRESSED_AUDIO}) {
        hdr.hw_type = type;
        std::memcpy(buf.data(), &hdr, sizeof(hdr));
        plugin.on_frame(&plugin, buf.data(), buf.size());
    }
    EXPECT_EQ(analysed, 2);
    plugin.stop(&plugin);
}
INSTANTIATE_TEST_SUITE_P(Kinds, MotionPlugin, ::testing::Values("motion_gate", "motion_pixel_diff"));

TEST(PluginManagerTest, StartFailsWithoutAnInput) {
    PluginManager pm;
    ASSERT_TRUE(pm.loadPipeline({fixture("store", "{}")}));
    std::string error;
    EXPECT_FALSE(pm.startAll(&error));
    EXPECT_FALSE(error.empty());
}

// GoogleTest main
int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
