#include "zm/platform.hpp"
#include <filesystem>
#include <gtest/gtest.h>
#include "zm/PipelineLoader.hpp"
#include <fstream>
#include <iostream>
#include <sstream>
#include <cstdio>

using namespace zm;

TEST(PipelineLoaderTest, JsonTreePreservesChildren) {
    const std::string f = "test_pipeline_tree.json";
    {
        std::ofstream o(f);
        o << R"({"plugins":[{"kind":"capture_rtsp_multi","children":[)"
             R"({"kind":"decode_ffmpeg","children":[{"kind":"detect_onnx"},{"kind":"store"}]})"
             R"(]}]})";
    }
    PipelineLoader loader(f);
    ASSERT_TRUE(loader.load());
    const auto& p = loader.getPipeline();
    ASSERT_EQ(p.size(), 4u);  // capture, decode, detect, store (DFS order)
    ASSERT_EQ(p[0].children.size(), 1u);
    EXPECT_EQ(p[0].children[0], 1);             // capture -> decode
    ASSERT_EQ(p[1].children.size(), 2u);
    EXPECT_EQ(p[1].children[0], 2);             // decode -> detect
    EXPECT_EQ(p[1].children[1], 3);             // decode -> store (branch)
    EXPECT_TRUE(p[2].children.empty());
    EXPECT_TRUE(p[3].children.empty());
    remove(f.c_str());
}

TEST(PipelineLoaderTest, FlatArrayLinearFallback) {
    const std::string f = "test_pipeline_flat.json";
    {
        std::ofstream o(f);
        o << R"({"plugins":[{"kind":"a"},{"kind":"b"},{"kind":"c"}]})";
    }
    PipelineLoader loader(f);
    ASSERT_TRUE(loader.load());
    const auto& p = loader.getPipeline();
    ASSERT_EQ(p.size(), 3u);
    EXPECT_EQ(p[0].children, (std::vector<int>{1}));
    EXPECT_EQ(p[1].children, (std::vector<int>{2}));
    EXPECT_TRUE(p[2].children.empty());
    remove(f.c_str());
}

// "-" reads the pipeline from stdin, as zm-api launches workers.
TEST(PipelineLoaderTest, DashReadsStdin) {
    std::istringstream in(R"({"plugins":[{"kind":"capture_rtsp_multi",)"
                          R"("cfg":{"streams":[{"url":"rtsp://10.0.0.5/live","username":"u","password":"p"}]},)"
                          R"("children":[{"kind":"store"}]}]})");
    std::streambuf* saved = std::cin.rdbuf(in.rdbuf());
    PipelineLoader loader("-");
    const bool ok = loader.load();
    std::cin.rdbuf(saved);
    ASSERT_TRUE(ok);
    const auto& p = loader.getPipeline();
    ASSERT_EQ(p.size(), 2u);
    EXPECT_EQ(p[0].children, (std::vector<int>{1}));
    EXPECT_NE(p[0].config_json.find("\"username\":\"u\""), std::string::npos);
    EXPECT_EQ(p[1].config_json, "{}");   // a plugin without a cfg takes its defaults
}

namespace {
bool loadFromStdin(const std::string& json, PipelineLoader& loader) {
    std::istringstream in(json);
    std::streambuf* saved = std::cin.rdbuf(in.rdbuf());
    const bool ok = loader.load();
    std::cin.rdbuf(saved);
    return ok;
}
}  // namespace

// A pushed pipeline holds nodes an API user wrote: they pick a plugin by kind,
// and may not name a library to load, at any depth.
TEST(PipelineLoaderTest, StdinRefusesPath) {
    for (const char* json : {
             R"({"plugins":[{"kind":"hello","path":"/tmp/evil.so"}]})",
             R"({"plugins":[{"kind":"a","children":[{"kind":"b","path":"/tmp/evil.so"}]}]})",
         }) {
        PipelineLoader loader("-");
        EXPECT_FALSE(loadFromStdin(json, loader)) << json;
        EXPECT_TRUE(loader.getPipeline().empty()) << json;
    }
}

// `kind` becomes part of the library path, so it can't walk out of the
// plugin directory either.
TEST(PipelineLoaderTest, StdinRefusesKindThatIsNotAPlainName) {
    PipelineLoader loader("-");
    EXPECT_FALSE(loadFromStdin(R"({"plugins":[{"kind":"../../tmp/evil"}]})", loader));
    EXPECT_TRUE(loader.getPipeline().empty());
}

// decode_detect loads the library its `decode_path` names.
TEST(PipelineLoaderTest, PushedPipelineRefusesDecodePath) {
    const std::string json =
        R"({"plugins":[{"kind":"decode_detect","cfg":{"decode_path":"/tmp/evil.so"}}]})";
    PipelineLoader fromStdin("-");
    EXPECT_FALSE(loadFromStdin(json, fromStdin));
    PipelineLoader configured("configure");
    EXPECT_FALSE(configured.loadText(json));
}

// A kind is looked for in the bundled directory, then the third-party one. With
// neither there, the path is the bundled one, so the load error names it.
TEST(PipelineLoaderTest, KindResolvesThroughPluginLibraryPath) {
    PipelineLoader loader("-");
    ASSERT_TRUE(loadFromStdin(R"({"plugins":[{"kind":"no_such_kind"}]})", loader));
    EXPECT_EQ(loader.getPipeline()[0].path, zm::plugin_library_path("no_such_kind"));
    EXPECT_EQ(zm::plugin_library_path("no_such_kind"),
              zm::plugins_dir() + "/no_such_kind/no_such_kind" + ZM_PLUGIN_EXT);
    EXPECT_EQ(std::filesystem::path(zm::third_party_plugins_dir()).filename(), "plugins-third-party");
}

// The worker hands the loader its catalog's answer, so the library opened is
// the one the catalog listed.
TEST(PipelineLoaderTest, KindResolverDecidesTheLibrary) {
    PipelineLoader loader("-");
    loader.setKindResolver([](const std::string& kind) { return "/catalog/" + kind + "/lib"; });
    ASSERT_TRUE(loadFromStdin(R"({"plugins":[{"kind":"a","children":[{"kind":"b"}]}]})", loader));
    EXPECT_EQ(loader.getPipeline()[0].path, "/catalog/a/lib");
    EXPECT_EQ(loader.getPipeline()[1].path, "/catalog/b/lib");
}

// A file on disk is the operator's own: `path` still works there.
TEST(PipelineLoaderTest, FileMayNamePath) {
    const std::string f = "test_pipeline_path.json";
    {
        std::ofstream o(f);
        o << R"({"plugins":[{"path":"/opt/plugins/mine.so"}]})";
    }
    PipelineLoader loader(f);
    ASSERT_TRUE(loader.load());
    EXPECT_EQ(loader.getPipeline()[0].path, "/opt/plugins/mine.so");
    remove(f.c_str());
}

// main omitted; use gtest_main
