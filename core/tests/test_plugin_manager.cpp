#include <gtest/gtest.h>
#include "zm/PluginManager.hpp"
#include "zm_plugin.h"
#include "zm/dl_compat.hpp"
#include <chrono>
#include <filesystem>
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
