#include "zm/WorkerHello.hpp"
#include "zm/platform.hpp"   // ZM_PLUGIN_EXT
#include "zm/sha256.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include "zm/net_compat.hpp"

using json = nlohmann::json;
namespace fs = std::filesystem;
using namespace zm::worker;

// ---------------------------------------------------------------------------
// SHA-256, FIPS 180-4 examples
// ---------------------------------------------------------------------------
TEST(Sha256, StandardVectors) {
    EXPECT_EQ(zm::Sha256::hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(zm::Sha256::hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(zm::Sha256::hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    EXPECT_EQ(zm::Sha256::hex(std::string(1000000, 'a')),
              "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(Sha256, IncrementalMatchesOneShotAcrossBlockBoundaries) {
    const std::string msg(200, 'x');
    for (size_t split : {1u, 55u, 56u, 63u, 64u, 65u, 119u}) {
        zm::Sha256 h;
        h.update(msg.substr(0, split));
        h.update(msg.substr(split));
        const auto d = h.digest();
        std::string hex;
        char buf[3];
        for (auto b : d) { std::snprintf(buf, sizeof(buf), "%02x", b); hex += buf; }
        EXPECT_EQ(hex, zm::Sha256::hex(msg)) << "split " << split;
    }
}

// ---------------------------------------------------------------------------
// Catalog from temporary plugin directories
// ---------------------------------------------------------------------------
class WorkerHelloTest : public ::testing::Test {
protected:
    fs::path dir, bundled, thirdParty;
    const Host host{1, "0.2.0"};
    void SetUp() override {
        dir = fs::temp_directory_path() / ("zm_hello_" + std::to_string(zm_getpid()));
        fs::remove_all(dir);
        bundled = dir / "plugins";
        thirdParty = dir / "plugins-third-party";
        fs::create_directories(bundled);
        add(bundled, "capture_rtsp_multi", R"({"kind":"capture_rtsp_multi","version":"1.2.0","plugin_abi":1})");
        add(bundled, "output_mqtt", R"({"kind":"output_mqtt","version":"1.0.0","plugin_abi":1})");
        add(bundled, "tracker", R"({"kind":"tracker","version":"0.9.0","plugin_abi":1})");
        write(bundled / "capture_rtsp_multi" / "capture_rtsp_multi.schema.json", R"({
            "x-plugin-kind":"capture_rtsp_multi","x-plugin-version":"1.2.0","type":"object",
            "properties":{"streams":{"type":"array","items":{"type":"object","properties":{
                "url":{"type":"string"},
                "login":{"type":"string","x-secret":true},
                "password":{"type":"string","x-secret":true}}}}}})");
        write(bundled / "output_mqtt" / "output_mqtt.schema.json", R"({
            "x-plugin-kind":"output_mqtt","x-plugin-version":"1.0.0","type":"object",
            "properties":{"host":{"type":"string"},"password":{"type":"string","x-secret":true}}})");
        // tracker has no schema
    }
    void TearDown() override { fs::remove_all(dir); }
    static void write(const fs::path& p, const std::string& s) { std::ofstream(p) << s; }
    // A plugin folder: plugin.json and, unless `library` is false, an (empty) library file.
    static void add(const fs::path& root, const std::string& folder, const std::string& pluginJson,
                    bool library = true) {
        fs::create_directories(root / folder);
        write(root / folder / "plugin.json", pluginJson);
        if (library) write(root / folder / (folder + ZM_PLUGIN_EXT), "");
    }
    static std::string meta(const std::string& kind, const std::string& more = "") {
        return R"({"kind":")" + kind + R"(","version":"1.0.0","plugin_abi":1)" + more + "}";
    }
    Catalog load() const { return load_catalog({bundled.string(), thirdParty.string()}, host); }
    static std::string reason(const Catalog& cat, const std::string& folder) {
        const auto* r = cat.find_rejected(folder);
        return r ? r->reason : "(not rejected)";
    }

    static json pipeline(const std::string& pass, const std::string& mqttPass = "m1") {
        return json::parse(R"({"plugins":[{"kind":"capture_rtsp_multi","cfg":{"streams":[
            {"url":"rtsp://10.0.0.5/live","login":"admin","password":")" + pass + R"("}]},
            "children":[{"kind":"tracker","cfg":{"iou_threshold":0.3}},
                        {"kind":"output_mqtt","cfg":{"host":"broker","password":")" + mqttPass + R"("}}]}]})");
    }
};

TEST_F(WorkerHelloTest, CatalogReadsPluginFolders) {
    const Catalog cat = load();
    ASSERT_TRUE(cat.error.empty()) << cat.error;
    EXPECT_TRUE(cat.rejected.empty());
    ASSERT_EQ(cat.plugins.size(), 3u);
    EXPECT_EQ(cat.plugins[0].kind, "capture_rtsp_multi");
    EXPECT_EQ(cat.plugins[1].kind, "output_mqtt");
    EXPECT_EQ(cat.plugins[2].kind, "tracker");
    const auto* cap = cat.find("capture_rtsp_multi");
    ASSERT_NE(cap, nullptr);
    EXPECT_EQ(cap->version, "1.2.0");
    EXPECT_EQ(cap->origin, Origin::Bundled);
    EXPECT_EQ(fs::path(cap->dir), bundled / "capture_rtsp_multi");
    EXPECT_EQ(cap->schema_sha256.rfind("sha256:", 0), 0u);
    EXPECT_EQ(cap->secret_keys, (std::set<std::string>{"login", "password"}));
    const auto* trk = cat.find("tracker");
    ASSERT_NE(trk, nullptr);
    EXPECT_TRUE(trk->schema.is_null());
    EXPECT_EQ(trk->version, "0.9.0") << "the version is plugin.json's, schema or not";
}

TEST_F(WorkerHelloTest, ThirdPartyPluginsAreMarked) {
    add(thirdParty, "acme_counter", meta("acme_counter", R"(,"vendor":"Acme")"));
    const Catalog cat = load();
    ASSERT_EQ(cat.plugins.size(), 4u);
    EXPECT_EQ(cat.plugins[0].kind, "acme_counter") << "sorted by kind across both directories";
    EXPECT_EQ(cat.plugins[0].origin, Origin::ThirdParty);
    EXPECT_EQ(cat.plugins[0].vendor, "Acme");
    EXPECT_STREQ(origin_name(Origin::ThirdParty), "third_party");
    EXPECT_STREQ(origin_name(Origin::Bundled), "bundled");
}

TEST_F(WorkerHelloTest, MissingThirdPartyDirIsFine) {
    ASSERT_FALSE(fs::exists(thirdParty));
    const Catalog cat = load();
    EXPECT_TRUE(cat.error.empty()) << cat.error;
    EXPECT_TRUE(cat.rejected.empty());
    const Catalog noName = load_catalog({bundled.string(), ""}, host);
    EXPECT_TRUE(noName.error.empty());
    EXPECT_EQ(noName.plugins.size(), 3u);
}

TEST_F(WorkerHelloTest, MissingBundledDirIsReported) {
    const Catalog cat = load_catalog({(dir / "nope").string(), thirdParty.string()}, host);
    EXPECT_FALSE(cat.error.empty());
    EXPECT_TRUE(cat.plugins.empty());
}

TEST_F(WorkerHelloTest, IgnoresWhatIsNotAPluginFolder) {
    write(bundled / "manifest.json", R"({"plugins":[{"kind":"ghost"}]})");
    write(bundled / ".DS_Store", "x");
    fs::create_directories(bundled / "stale");
    write(bundled / "stale" / (std::string("stale") + ZM_PLUGIN_EXT), "");   // a library, no plugin.json
    const Catalog cat = load();
    EXPECT_EQ(cat.plugins.size(), 3u);
    EXPECT_TRUE(cat.rejected.empty());
    EXPECT_EQ(cat.find("stale"), nullptr);
}

TEST_F(WorkerHelloTest, RejectsBadPluginJson) {
    add(bundled, "broken", "{not json");
    add(bundled, "no_version", R"({"kind":"no_version","plugin_abi":1})");
    add(bundled, "kind_is_number", R"({"kind":5,"version":"1.0.0","plugin_abi":1})");
    add(bundled, "abi_is_text", R"({"kind":"abi_is_text","version":"1.0.0","plugin_abi":"1"})");
    add(bundled, "not_an_object", "[1,2]");
    add(bundled, "renamed", meta("something_else"));
    add(bundled, "Camera", meta("Camera"));   // not "Tracker": macOS would open tracker/
    add(bundled, "my.plugin", meta("my.plugin"));
    add(bundled, "future", R"({"kind":"future","version":"1.0.0","plugin_abi":2})");
    add(bundled, "too_new", meta("too_new", R"(,"zm_next_min":"0.3.0")"));
    add(bundled, "bad_min", meta("bad_min", R"(,"zm_next_min":"soon")"));
    add(bundled, "min_ok", meta("min_ok", R"(,"zm_next_min":"0.2.0")"));
    add(bundled, "no_library", meta("no_library"), /*library=*/false);
    add(bundled, "bad_requires", meta("bad_requires", R"(,"requires":"tracker")"));
    const Catalog cat = load();
    EXPECT_NE(reason(cat, "broken").find("plugin.json is not valid JSON"), std::string::npos);
    for (const char* k : {"no_version", "kind_is_number", "abi_is_text", "not_an_object", "bad_requires"})
        EXPECT_NE(reason(cat, k).find("plugin.json needs kind, version and plugin_abi"), std::string::npos) << k;
    EXPECT_NE(reason(cat, "renamed").find("kind 'something_else' does not match its folder"), std::string::npos);
    for (const char* k : {"Camera", "my.plugin"})
        EXPECT_NE(reason(cat, k).find("folder name must be lower-case letters, digits and _"), std::string::npos) << k;
    EXPECT_NE(reason(cat, "future").find("built for plugin ABI 2, this zm-next has 1"), std::string::npos);
    EXPECT_NE(reason(cat, "too_new").find("needs zm-next 0.3.0 or newer, this is 0.2.0"), std::string::npos);
    EXPECT_NE(reason(cat, "bad_min").find("zm_next_min 'soon' is not a version"), std::string::npos);
    EXPECT_NE(reason(cat, "no_library").find(std::string("no_library") + ZM_PLUGIN_EXT + " is missing"),
              std::string::npos);
    EXPECT_NE(cat.find("min_ok"), nullptr);
    EXPECT_EQ(cat.plugins.size(), 4u) << "the three good ones and min_ok";
    EXPECT_EQ(cat.rejected.size(), 13u);
    for (const auto& r : cat.rejected) EXPECT_EQ(cat.find(r.kind), nullptr) << r.kind;
}

TEST_F(WorkerHelloTest, ThirdPartyCannotTakeABundledName) {
    add(thirdParty, "tracker", R"({"kind":"tracker","version":"9.9.9","plugin_abi":1})");
    const Catalog cat = load();
    const auto* trk = cat.find("tracker");
    ASSERT_NE(trk, nullptr);
    EXPECT_EQ(trk->version, "0.9.0");
    EXPECT_EQ(trk->origin, Origin::Bundled);
    ASSERT_EQ(cat.rejected.size(), 1u);
    EXPECT_EQ(fs::path(cat.rejected[0].dir), thirdParty / "tracker");
    EXPECT_NE(cat.rejected[0].reason.find("a plugin named 'tracker' ships with zm-next"), std::string::npos);
}

TEST_F(WorkerHelloTest, RejectsPluginsWhoseRequirementIsGone) {
    add(bundled, "a", meta("a", R"(,"requires":["b"])"));
    add(bundled, "b", meta("b", R"(,"requires":["c"])"));
    add(bundled, "c", meta("c"), /*library=*/false);
    add(bundled, "d", meta("d", R"(,"requires":["e"])"));
    add(bundled, "e", meta("e", R"(,"requires":["d"])"));
    add(thirdParty, "f", meta("f", R"(,"requires":["tracker"])"));
    const Catalog cat = load();
    EXPECT_NE(reason(cat, "b").find("needs plugin 'c', which is not installed"), std::string::npos);
    EXPECT_NE(reason(cat, "a").find("needs plugin 'b', which is not installed"), std::string::npos);
    EXPECT_NE(cat.find("d"), nullptr) << "two plugins that need each other are both there";
    EXPECT_NE(cat.find("e"), nullptr);
    ASSERT_NE(cat.find("f"), nullptr) << "a third-party plugin may need a bundled one";
    EXPECT_EQ(cat.find("f")->needs, std::vector<std::string>{"tracker"});
}

// The bundled directory owns a name once it has a folder of that name, plugin
// or not: the loader opens plugins/<kind>/ first, so nothing else may be listed
// under it.
TEST_F(WorkerHelloTest, ThirdPartyCannotTakeABundledFolderName) {
    fs::create_directories(bundled / "stale");
    write(bundled / "stale" / (std::string("stale") + ZM_PLUGIN_EXT), "");   // a library, no plugin.json
    add(thirdParty, "stale", meta("stale"));
    const Catalog cat = load();
    EXPECT_EQ(cat.find("stale"), nullptr);
    EXPECT_NE(reason(cat, "stale").find("ships with zm-next"), std::string::npos);
}

TEST_F(WorkerHelloTest, ABundledFoldersOwnReasonComesFirst) {
    add(bundled, "future", R"({"kind":"future","version":"1.0.0","plugin_abi":2})");
    add(thirdParty, "future", meta("future"));
    const Catalog cat = load();
    ASSERT_EQ(cat.rejected.size(), 2u);
    EXPECT_EQ(cat.rejected[0].origin, Origin::Bundled);
    EXPECT_EQ(cat.rejected[1].origin, Origin::ThirdParty);
    EXPECT_NE(reason(cat, "future").find("plugin ABI 2"), std::string::npos) << reason(cat, "future");
}

TEST_F(WorkerHelloTest, CatalogGivesTheLibraryToOpen) {
    add(thirdParty, "acme_counter", meta("acme_counter"));
    const Catalog cat = load();
    EXPECT_EQ(fs::path(cat.find("tracker")->library), bundled / "tracker" / (std::string("tracker") + ZM_PLUGIN_EXT));
    EXPECT_EQ(fs::path(cat.find("acme_counter")->library),
              thirdParty / "acme_counter" / (std::string("acme_counter") + ZM_PLUGIN_EXT));
}

// A schema someone else wrote can hold anything. It must cost that plugin its
// secret marking at most, never the worker.
TEST_F(WorkerHelloTest, AnOddSchemaDoesNotStopTheScan) {
    add(thirdParty, "odd", meta("odd"));
    write(thirdParty / "odd" / "odd.schema.json",
          R"({"type":"object","properties":{"a":{"type":"string","x-secret":"true"},"b":{"x-secret":true},"c":7},
              "items":3,"oneOf":{"x":1}})");
    add(thirdParty, "not_object", meta("not_object"));
    write(thirdParty / "not_object" / "not_object.schema.json", R"([1,2,3])");
    Catalog cat;
    ASSERT_NO_THROW(cat = load());
    ASSERT_NE(cat.find("odd"), nullptr);
    EXPECT_EQ(cat.find("odd")->secret_keys, std::set<std::string>{"b"});
    EXPECT_NE(cat.find("not_object"), nullptr);
    EXPECT_NE(cat.find("tracker"), nullptr);
    ASSERT_NO_THROW(describe_plugins(cat, {}));
}

// Folder names and install paths come from the file system and need not be
// UTF-8, which a plain dump() refuses.
TEST(CatalogText, DumpLossyTakesTextThatIsNotUtf8) {
    Catalog cat;
    cat.rejected.push_back({"bad\xff\xfename", "/opt/zm\xffnext/plugins/bad", "folder name must be ...", Origin::Bundled});
    HelloFacts facts{"0.2.0", "abc", 1, 1, "unconfigured", {}};
    const json hello = hello_public(facts, cat, nullptr);
    EXPECT_THROW(hello.dump(), json::exception);
    std::string text;
    ASSERT_NO_THROW(text = dump_lossy(hello));
    EXPECT_NE(text.find("plugins_rejected"), std::string::npos);
    ASSERT_NO_THROW(dump_lossy(catalog_json(facts, cat), 2));
}

TEST(CatalogVersion, AtLeast) {
    EXPECT_TRUE(version_at_least("0.2.0", "0.2.0"));
    EXPECT_TRUE(version_at_least("0.10.0", "0.9.9"));
    EXPECT_FALSE(version_at_least("0.1.9", "0.2.0"));
    EXPECT_TRUE(version_at_least("0.2", "0.2.0"));
    EXPECT_TRUE(version_at_least("1", "0.9"));
    EXPECT_FALSE(version_at_least("x", "0.1"));
    EXPECT_FALSE(version_at_least("0.2.0", ""));
    EXPECT_FALSE(version_at_least("0.2.0", "1.-1"));
    EXPECT_FALSE(version_at_least("0.2.0", "0.2.0-rc1"));
}

TEST_F(WorkerHelloTest, RedactionRemovesSchemaAndDefaultSecretsAtAnyDepth) {
    const Catalog cat = load();
    std::vector<std::pair<std::string, std::string>> secrets;
    const json red = redact_pipeline(pipeline("hunter2"), cat, &secrets);
    const std::string text = red.dump();
    EXPECT_EQ(text.find("hunter2"), std::string::npos);
    EXPECT_EQ(text.find("admin"), std::string::npos) << "schema x-secret 'login'";
    EXPECT_EQ(text.find("m1"), std::string::npos);
    EXPECT_NE(text.find("rtsp://10.0.0.5/live"), std::string::npos) << "non-secret kept";
    EXPECT_NE(text.find("0.3"), std::string::npos);
    EXPECT_EQ(secrets.size(), 3u);
}

TEST_F(WorkerHelloTest, PipelineHashIgnoresSecretsButSeesEverythingElse) {
    const Catalog cat = load();
    EXPECT_EQ(pipeline_hash(pipeline("a"), cat), pipeline_hash(pipeline("b"), cat));
    json changed = pipeline("a");
    changed["plugins"][0]["children"][0]["cfg"]["iou_threshold"] = 0.4;
    EXPECT_NE(pipeline_hash(pipeline("a"), cat), pipeline_hash(changed, cat));
}

TEST_F(WorkerHelloTest, SecretsFingerprintChangesWithSecretsAndSalt) {
    const Catalog cat = load();
    const std::string a = secrets_fingerprint(pipeline("a"), cat, "salt1");
    EXPECT_NE(a, secrets_fingerprint(pipeline("b"), cat, "salt1"));
    EXPECT_NE(a, secrets_fingerprint(pipeline("a", "m2"), cat, "salt1"));
    EXPECT_NE(a, secrets_fingerprint(pipeline("a"), cat, "salt2"));
    EXPECT_EQ(a, secrets_fingerprint(pipeline("a"), cat, "salt1"));
    EXPECT_EQ(secrets_fingerprint(json::parse(R"({"plugins":[{"kind":"tracker","cfg":{}}]})"), cat, "s"), "");
}

TEST_F(WorkerHelloTest, HelloHasNoSecretsAndControlExtraIsSeparate) {
    const Catalog cat = load();
    HelloFacts facts{"0.1.0", "abc1234", 1, 3, "running", {"metal"}};
    const json p = pipeline("hunter2");
    const json pub = hello_public(facts, cat, &p);
    const std::string text = pub.dump();
    EXPECT_EQ(text.find("hunter2"), std::string::npos);
    EXPECT_EQ(pub["state"], "running");
    EXPECT_EQ(pub["monitor_id"], 3);
    EXPECT_EQ(pub["zm_next"]["plugin_abi"], 1);
    EXPECT_EQ(pub["plugins"].size(), 3u);
    EXPECT_TRUE(pub["plugins"][2]["schema_sha256"].is_null());
    EXPECT_EQ(pub["plugins"][2]["version"], "0.9.0");
    EXPECT_EQ(pub["plugins"][2]["origin"], "bundled");
    EXPECT_FALSE(pub.contains("plugins_rejected")) << "left out when nothing was rejected";
    EXPECT_FALSE(pub.contains("secrets_fingerprint"));
    const json extra = hello_control_extra(cat, &p, "");
    EXPECT_EQ(extra["secrets_fingerprint"].get<std::string>().rfind("sha256:", 0), 0u);

    const json unconfigured = hello_public(facts, cat, nullptr);
    EXPECT_TRUE(unconfigured["pipeline_hash"].is_null());
}

TEST_F(WorkerHelloTest, DescribePluginsReturnsSchemas) {
    const Catalog cat = load();
    const json all = describe_plugins(cat, {});
    EXPECT_TRUE(all.contains("capture_rtsp_multi"));
    EXPECT_TRUE(all.contains("output_mqtt"));
    EXPECT_FALSE(all.contains("tracker")) << "no schema, not described";
    const json some = describe_plugins(cat, {"output_mqtt", "tracker", "nope"});
    EXPECT_EQ(some["output_mqtt"]["version"], "1.0.0");
    EXPECT_TRUE(some["tracker"].is_null());
    EXPECT_TRUE(some["nope"].is_null());
}

TEST_F(WorkerHelloTest, HelloMarksOriginAndListsRejects) {
    add(thirdParty, "acme_counter", meta("acme_counter"));
    add(thirdParty, "future", R"({"kind":"future","version":"1.0.0","plugin_abi":2})");
    const Catalog cat = load();
    HelloFacts facts{"0.2.0", "abc1234", 1, 3, "unconfigured", {}};
    const json pub = hello_public(facts, cat, nullptr);
    ASSERT_EQ(pub["plugins"].size(), 4u);
    EXPECT_EQ(pub["plugins"][0]["kind"], "acme_counter");
    EXPECT_EQ(pub["plugins"][0]["origin"], "third_party");
    ASSERT_EQ(pub["plugins_rejected"].size(), 1u);
    EXPECT_EQ(pub["plugins_rejected"][0]["kind"], "future");
    EXPECT_EQ(fs::path(pub["plugins_rejected"][0]["dir"].get<std::string>()), thirdParty / "future");
    EXPECT_NE(pub["plugins_rejected"][0]["reason"].get<std::string>().find("plugin ABI 2"), std::string::npos);
}

TEST_F(WorkerHelloTest, CatalogJsonHasSchemasAndRejects) {
    add(thirdParty, "acme_counter", meta("acme_counter", R"(,"vendor":"Acme","requires":["tracker"])"));
    add(thirdParty, "future", R"({"kind":"future","version":"1.0.0","plugin_abi":2})");
    const Catalog cat = load();
    HelloFacts facts{"0.2.0", "abc1234", 1, 0, "", {"metal"}};
    const json out = catalog_json(facts, cat);
    EXPECT_EQ(out["zm_next"]["version"], "0.2.0");
    EXPECT_EQ(out["zm_next"]["plugin_abi"], 1);
    EXPECT_EQ(out["hw"]["backends"], json::array({"metal"}));
    EXPECT_FALSE(out.contains("monitor_id")) << "nothing about a worker";
    EXPECT_FALSE(out.contains("state"));
    ASSERT_EQ(out["plugins"].size(), 4u);
    const json& acme = out["plugins"][0];
    EXPECT_EQ(acme["kind"], "acme_counter");
    EXPECT_EQ(acme["origin"], "third_party");
    EXPECT_EQ(acme["vendor"], "Acme");
    EXPECT_EQ(acme["requires"], json::array({"tracker"}));
    EXPECT_TRUE(acme["schema"].is_null());
    EXPECT_TRUE(acme["schema_sha256"].is_null());
    const json& cap = out["plugins"][1];
    EXPECT_EQ(cap["schema"]["x-plugin-kind"], "capture_rtsp_multi");
    EXPECT_EQ(cap["schema_sha256"].get<std::string>().rfind("sha256:", 0), 0u);
    EXPECT_TRUE(cap["vendor"].is_null());
    ASSERT_EQ(out["plugins_rejected"].size(), 1u);
    EXPECT_EQ(out["plugins_rejected"][0]["kind"], "future");
    EXPECT_EQ(out["plugins_rejected"][0]["origin"], "third_party");
    EXPECT_FALSE(out.contains("catalog_error"));

    const Catalog none = load_catalog({(dir / "nope").string(), ""}, host);
    EXPECT_TRUE(catalog_json(facts, none).contains("catalog_error"));
    EXPECT_TRUE(catalog_json(facts, none)["plugins_rejected"].is_array()) << "always there, unlike the hello";
}
