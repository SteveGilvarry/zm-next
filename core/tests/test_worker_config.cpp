#include "zm/Redactor.hpp"
#include "zm/WorkerConfig.hpp"
#include "zm/WorkerHello.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

using json = nlohmann::json;
using namespace zm::worker;

namespace {

// A catalog built in memory: one plugin with a schema, one without.
Catalog test_catalog() {
    Catalog cat;
    PluginInfo cap;
    cap.kind = "capture_rtsp_multi";
    cap.schema = json::parse(R"({
        "type":"object","additionalProperties":false,
        "properties":{"streams":{"type":"array","items":{"type":"object","additionalProperties":false,
            "required":["url"],
            "properties":{
                "url":{"type":"string"},
                "transport":{"type":"string","enum":["tcp","udp"]},
                "max_retry_attempts":{"type":"integer","minimum":-1},
                "username":{"type":"string","x-secret":true},
                "password":{"type":"string","x-secret":true}}}}}})");
    cap.secret_keys = {"username", "password"};
    cat.plugins.push_back(cap);
    PluginInfo trk;
    trk.kind = "tracker";
    trk.schema = json::parse(R"({"type":"object","additionalProperties":false,
        "properties":{"iou_threshold":{"type":"number","exclusiveMinimum":0,"maximum":1},
                      "stream_filter":{"type":"array","minItems":1,"maxItems":1,"items":{"type":"integer"}}}})");
    cat.plugins.push_back(trk);
    PluginInfo noSchema;
    noSchema.kind = "capture_file";
    cat.plugins.push_back(noSchema);
    return cat;
}

json pipeline_with(const json& streamCfg, const json& children = json::array()) {
    return {{"plugins", json::array({{{"id", "cap"}, {"kind", "capture_rtsp_multi"},
                                      {"cfg", {{"streams", json::array({streamCfg})}}},
                                      {"children", children}}})}};
}

bool has_error(const std::vector<ConfigError>& errors, const std::string& path, const std::string& msgPart) {
    return std::any_of(errors.begin(), errors.end(), [&](const ConfigError& e) {
        return e.path == path && e.message.find(msgPart) != std::string::npos;
    });
}

std::string dump(const std::vector<ConfigError>& errors) { return errors_json(errors).dump(); }

}  // namespace

TEST(WorkerConfig, ValidPipelineWithReferencesPasses) {
    const auto cat = test_catalog();
    const json p = pipeline_with({{"url", "rtsp://10.0.0.5/102"},
                                  {"username", {{"$secret", "cam.user"}}},
                                  {"password", {{"$secret", "cam.pass"}}}},
                                 json::array({{{"kind", "tracker"}, {"cfg", {{"iou_threshold", 0.3}}},
                                               {"queue_depth", 4}}}));
    const auto errors = validate_pipeline(p, cat, {{"cam.user", "admin"}, {"cam.pass", "p@ss:w/d"}});
    EXPECT_TRUE(errors.empty()) << dump(errors);
}

TEST(WorkerConfig, SchemaRulesReportPathAndRule) {
    const auto cat = test_catalog();
    const json p = pipeline_with({{"transport", "http"}, {"max_retry_attempts", 2.5}, {"bogus", 1}},
                                 json::array({{{"kind", "tracker"}, {"cfg", {{"iou_threshold", 1.5}}}},
                                              {{"kind", "tracker"}, {"cfg", {{"iou_threshold", 0}}}}}));
    const auto errors = validate_pipeline(p, cat, json::object());
    EXPECT_TRUE(has_error(errors, "plugins[0].cfg.streams[0].url", "is required")) << dump(errors);
    EXPECT_TRUE(has_error(errors, "plugins[0].cfg.streams[0].transport", "must be one of [\"tcp\",\"udp\"]"));
    EXPECT_TRUE(has_error(errors, "plugins[0].cfg.streams[0].max_retry_attempts", "must be an integer"));
    EXPECT_TRUE(has_error(errors, "plugins[0].cfg.streams[0].bogus", "unknown key"));
    EXPECT_TRUE(has_error(errors, "plugins[0].children[0].cfg.iou_threshold", "must be <= 1"));
    EXPECT_TRUE(has_error(errors, "plugins[0].children[1].cfg.iou_threshold", "must be > 0"));
    EXPECT_EQ(errors.size(), 6u) << dump(errors);
}

TEST(WorkerConfig, IntegralFloatCountsAsInteger) {
    const auto cat = test_catalog();
    const auto errors = validate_pipeline(pipeline_with({{"url", "rtsp://h/"}, {"max_retry_attempts", 5.0}}),
                                          cat, json::object());
    EXPECT_TRUE(errors.empty()) << dump(errors);
}

TEST(WorkerConfig, ArrayItemCountsChecked) {
    const auto cat = test_catalog();
    const auto with = [&](const json& sf) {
        return validate_pipeline(pipeline_with({{"url", "rtsp://h/"}},
                                               json::array({{{"kind", "tracker"}, {"cfg", {{"stream_filter", sf}}}}})),
                                 cat, json::object());
    };
    EXPECT_TRUE(with(json::array({1})).empty());
    auto errors = with(json::array({0, 1}));
    EXPECT_TRUE(has_error(errors, "plugins[0].children[0].cfg.stream_filter", "must have at most 1 item")) << dump(errors);
    EXPECT_EQ(errors.size(), 1u) << dump(errors);
    errors = with(json::array());
    EXPECT_TRUE(has_error(errors, "plugins[0].children[0].cfg.stream_filter", "must have at least 1 item")) << dump(errors);
}

TEST(WorkerConfig, SecretsMustBeReferencesAndExist) {
    const auto cat = test_catalog();
    const json p = pipeline_with({{"url", "rtsp://h/"},
                                  {"username", "admin"},
                                  {"password", {{"$secret", "missing"}}}});
    const auto errors = validate_pipeline(p, cat, {{"other", "x"}});
    EXPECT_TRUE(has_error(errors, "plugins[0].cfg.streams[0].username", "must be a $secret reference"));
    EXPECT_TRUE(has_error(errors, "plugins[0].cfg.streams[0].password", "unknown secret 'missing'"));
    // The literal value is never echoed back.
    EXPECT_EQ(dump(errors).find("admin"), std::string::npos);
}

TEST(WorkerConfig, ReferenceShapeAndTypeChecked) {
    const auto cat = test_catalog();
    json p = pipeline_with({{"url", "rtsp://h/"}, {"password", {{"$secret", "a"}, {"extra", 1}}}},
                           json::array({{{"kind", "tracker"}, {"cfg", {{"iou_threshold", {{"$secret", "a"}}}}}},
                                        {{"kind", "capture_file"}, {"cfg", {{"token", {{"$secret", "nope"}}}}}}}));
    const auto errors = validate_pipeline(p, cat, {{"a", "secret-a"}});
    EXPECT_TRUE(has_error(errors, "plugins[0].cfg.streams[0].password", "no other keys")) << dump(errors);
    EXPECT_TRUE(has_error(errors, "plugins[0].children[0].cfg.iou_threshold", "can only replace a string"));
    // References are checked in plugins without a schema too.
    EXPECT_TRUE(has_error(errors, "plugins[0].children[1].cfg.token", "unknown secret 'nope'"));
}

// A plugin that is on disk but was turned away is named with the reason, so the
// operator isn't told to install what is already there.
TEST(WorkerConfig, RejectedKindSaysWhy) {
    auto cat = test_catalog();
    cat.rejected.push_back({"acme_counter", "/x/plugins-third-party/acme_counter",
                            "built for plugin ABI 2, this zm-next has 1", Origin::ThirdParty});
    const json p = {{"plugins", json::array({{{"kind", "acme_counter"}}})}};
    const auto errors = validate_pipeline(p, cat, json::object());
    EXPECT_TRUE(has_error(errors, "plugins[0].kind",
                          "plugin 'acme_counter' is installed but can't be used: built for plugin ABI 2"))
        << dump(errors);
}

// The check zm-core runs on a pipeline given at start, before it loads anything.
TEST(WorkerConfig, MissingPluginsWalksChildren) {
    auto cat = test_catalog();
    cat.rejected.push_back({"acme_counter", "/x", "built for plugin ABI 2, this zm-next has 1", Origin::ThirdParty});
    const json p = json::parse(R"({"plugins":[
        {"kind":"capture_rtsp_multi","children":[
            {"kind":"tracker","children":[{"kind":"gone"}]},
            {"kind":"acme_counter"},
            {"path":"/opt/mine.so"},
            {"kind":7}]}]})");
    const auto errors = missing_plugins(p, cat);
    ASSERT_EQ(errors.size(), 2u) << dump(errors);
    EXPECT_TRUE(has_error(errors, "plugins[0].children[0].children[0].kind", "plugin 'gone' is not installed"));
    EXPECT_TRUE(has_error(errors, "plugins[0].children[1].kind", "plugin 'acme_counter' is installed but can't be used"));
    EXPECT_TRUE(missing_plugins(json::parse(R"({"plugins":[{"kind":"tracker"}]})"), cat).empty());
    EXPECT_TRUE(missing_plugins(json::parse(R"([1,2])"), cat).empty()) << "not this check's business";
    EXPECT_TRUE(missing_plugins(json::parse(R"({"plugins":{"kind":"gone"}})"), cat).empty());
}

TEST(WorkerConfig, NodeRules) {
    const auto cat = test_catalog();
    const json p = {{"plugins", json::array({
        {{"kind", "capture_rtsp_multi"}, {"path", "/tmp/evil.so"}, {"cfg", json::object()}, {"config", json::object()}},
        {{"kind", "not_built"}, {"queue_depth", 0}, {"colour", "red"}},
        {{"id", 7}},
    })}};
    const auto errors = validate_pipeline(p, cat, json::object());
    EXPECT_TRUE(has_error(errors, "plugins[0].path", "not accepted in configure")) << dump(errors);
    EXPECT_TRUE(has_error(errors, "plugins[0]", "not both"));
    EXPECT_TRUE(has_error(errors, "plugins[1].kind", "plugin 'not_built' is not installed"));
    EXPECT_TRUE(has_error(errors, "plugins[1].queue_depth", ">= 1"));
    EXPECT_TRUE(has_error(errors, "plugins[1].colour", "unknown key"));
    EXPECT_TRUE(has_error(errors, "plugins[2].kind", "is required"));
    EXPECT_TRUE(has_error(errors, "plugins[2].id", "must be a string"));

    // worker_stream: a non-negative integer, on the input (top-level) node only.
    const json ws = {{"plugins", json::array({
        {{"kind", "capture_rtsp_multi"}, {"worker_stream", 1},
         {"children", json::array({{{"kind", "tracker"}, {"worker_stream", 0}}})}},
        {{"kind", "capture_file"}, {"worker_stream", -1}},
        {{"kind", "capture_file"}, {"worker_stream", "main"}},
    })}};
    const auto wsErrors = validate_pipeline(ws, cat, json::object());
    EXPECT_FALSE(has_error(wsErrors, "plugins[0].worker_stream", "")) << dump(wsErrors);
    EXPECT_TRUE(has_error(wsErrors, "plugins[0].children[0].worker_stream", "only allowed on the input"));
    EXPECT_TRUE(has_error(wsErrors, "plugins[1].worker_stream", ">= 0"));
    EXPECT_TRUE(has_error(wsErrors, "plugins[2].worker_stream", ">= 0"));

    EXPECT_TRUE(has_error(validate_pipeline({{"plugins", json::array()}}, cat, json::object()), "plugins", "non-empty"));
    EXPECT_TRUE(has_error(validate_pipeline(p, cat, {{"k", 5}}), "secrets.k", "must be a string"));
}

TEST(WorkerConfig, PlacementFollowsTheFramesEachPluginTakes) {
    Catalog cat = test_catalog();
    auto add = [&](const char* kind, const char* frames) {
        PluginInfo p;
        p.kind = kind;
        p.schema = json::parse(std::string(R"({"type":"object","x-frames":)") + frames + "}");
        cat.plugins.push_back(p);
    };
    add("decode_ffmpeg", R"({"in":"compressed","out":"decoded"})");
    add("encode_ffmpeg", R"({"in":"decoded","out":"compressed"})");
    add("privacy_mask", R"({"in":"decoded"})");
    add("store", R"({"in":"compressed"})");
    // json::array throughout: a braced list of one json is a copy, not an array, on some compilers.
    auto node = [](const char* kind, std::vector<json> children = {}) {
        return json{{"kind", kind}, {"children", json(children)}};
    };
    using L = std::vector<json>;
    auto check = [&](const json& top) { return validate_pipeline({{"plugins", json(L{top})}}, cat, json::object()); };

    // The masked recording chain, with a passthrough store beside it and a
    // plugin that says nothing about frames (tracker) in the middle.
    const json masked = node("decode_ffmpeg", L{node("tracker", L{node("privacy_mask",
                             L{node("encode_ffmpeg", L{node("store")})})})});
    const auto ok = check(node("capture_file", L{node("store"), masked}));
    EXPECT_TRUE(ok.empty()) << dump(ok);

    const auto bad = check(node("capture_file", L{
        node("privacy_mask"),                                             // nothing decoded to mask
        node("decode_ffmpeg", L{node("privacy_mask", L{node("store")}),   // no encoder before the store
                                node("encode_ffmpeg", L{node("privacy_mask")})})}));
    EXPECT_TRUE(has_error(bad, "plugins[0].children[0]", "privacy_mask takes decoded video")) << dump(bad);
    EXPECT_TRUE(has_error(bad, "plugins[0].children[1].children[0].children[0]", "store takes compressed video"));
    EXPECT_TRUE(has_error(bad, "plugins[0].children[1].children[1].children[0]", "its parent encode_ffmpeg sends compressed"));
    EXPECT_EQ(bad.size(), 3u) << dump(bad);
}

TEST(WorkerConfig, AMaskedPipelineCannotRecordOrShowUnmaskedVideoByAccident) {
    Catalog cat = test_catalog();
    auto add = [&](const char* kind, const char* extra) {
        PluginInfo p;
        p.kind = kind;
        p.schema = json::parse(std::string(R"({"type":"object",)") + extra + "}");
        cat.plugins.push_back(p);
    };
    add("decode_ffmpeg", R"("x-frames":{"in":"compressed","out":"decoded"})");
    add("encode_ffmpeg", R"("x-frames":{"in":"decoded","out":"compressed"})");
    add("privacy_mask", R"("x-frames":{"in":"decoded"},"x-privacy":"mask")");
    add("store", R"("x-frames":{"in":"compressed"},"x-privacy":"sink")");
    using L = std::vector<json>;
    const json O = json::object();   // a bare {} is null, not an object
    auto node = [](const char* kind, json cfg = json::object(), std::vector<json> children = {}) {
        return json{{"kind", kind}, {"cfg", cfg}, {"children", json(children)}};
    };
    auto chain = [&, O](json encCfg, json storeCfg) {
        return node("decode_ffmpeg", O, L{node("privacy_mask", O, L{node("encode_ffmpeg", encCfg,
                                                                           L{node("store", storeCfg)})})});
    };
    auto check = [&](json top) { return validate_pipeline({{"plugins", json(L{top})}}, cat, json::object()); };
    const json good = chain({{"output_stream_id", 100}}, {{"stream_filter", L{100}}});

    json top = node("capture_file", O, L{good});
    top["worker_stream"] = 100;
    EXPECT_TRUE(check(top).empty()) << dump(check(top));

    // Live view left on the camera's stream; a passthrough store beside the mask.
    json leaky = node("capture_file", O, L{node("store"), good});
    auto errors = check(leaky);
    EXPECT_TRUE(has_error(errors, "plugins[0].children[0]", "unmasked video")) << dump(errors);
    EXPECT_TRUE(has_error(errors, "plugins[0].worker_stream", "live view would show"));
    EXPECT_EQ(errors.size(), 2u) << dump(errors);

    // Both are allowed when asked for by name.
    json meant = node("capture_file", O, L{node("store", {{"allow_unmasked", true}}), good});
    meant["allow_unmasked_live"] = true;
    EXPECT_TRUE(check(meant).empty()) << dump(check(meant));

    // The encoder needs its own stream id, and the store below must name it.
    json noId = node("capture_file", O, L{chain(json::object(), json::object())});
    noId["allow_unmasked_live"] = true;
    EXPECT_TRUE(has_error(check(noId), "plugins[0].children[0].children[0].children[0]", "needs output_stream_id"));
    json wrong = node("capture_file", O, L{chain({{"output_stream_id", 100}}, {{"stream_filter", L{0}}})});
    wrong["worker_stream"] = 100;
    EXPECT_TRUE(has_error(check(wrong), "plugins[0].children[0].children[0].children[0].children[0]",
                          "must set stream_filter to [100]"));

    // No mask, no rules: a plain recording pipeline is untouched.
    EXPECT_TRUE(check(node("capture_file", O, L{node("store"), node("decode_ffmpeg")})).empty());
}

// lpr writes pictures only when it is given a folder, so it is a sink only then.
class LprAndMask : public ::testing::Test {
protected:
    void SetUp() override {
        add("decode_ffmpeg", R"("x-frames":{"in":"compressed","out":"decoded"})");
        add("encode_ffmpeg", R"("x-frames":{"in":"decoded","out":"compressed"})");
        add("privacy_mask", R"("x-frames":{"in":"decoded"},"x-privacy":"mask")");
        add("lpr", R"("x-frames":{"in":"decoded"},"x-privacy":"sink","x-privacy-when":"log_dir")");
    }
    std::vector<ConfigError> check(json lpr_cfg) {   // capture -> decode -> lpr -> mask -> encode
        using L = std::vector<json>;
        const json O = json::object();
        const auto node = [](const char* kind, json cfg, L children) {
            return json{{"kind", kind}, {"cfg", cfg}, {"children", json(children)}};
        };
        const json encode = node("encode_ffmpeg", {{"output_stream_id", 100}}, L{});
        const json lpr = node("lpr", lpr_cfg, L{node("privacy_mask", O, L{encode})});
        json top = node("capture_file", O, L{node("decode_ffmpeg", O, L{lpr})});
        top["worker_stream"] = 100;
        return validate_pipeline({{"plugins", json(L{top})}}, cat, json::object());
    }
    Catalog cat = test_catalog();

private:
    void add(const char* kind, const std::string& extra) {
        PluginInfo i;
        i.kind = kind;
        i.schema = json::parse(R"({"type":"object",)" + extra + "}");
        cat.plugins.push_back(i);
    }
};

TEST_F(LprAndMask, LprAboveMaskIsFineWithoutLog) {
    EXPECT_TRUE(check(json::object()).empty()) << dump(check(json::object()));
    EXPECT_TRUE(check({{"log_dir", ""}}).empty());
}

TEST_F(LprAndMask, LprLogAboveMaskIsRejected) {
    const auto errors = check({{"log_dir", "/var/plates"}});
    EXPECT_EQ(errors.size(), 1u) << dump(errors);
    EXPECT_TRUE(has_error(errors, "plugins[0].children[0].children[0]", "unmasked")) << dump(errors);
}

TEST_F(LprAndMask, LprLogAllowedOnPurpose) {
    EXPECT_TRUE(check({{"log_dir", "/var/plates"}, {"allow_unmasked", true}}).empty());
}

TEST(WorkerConfig, ResolveReplacesReferencesAndRecordsPointers) {
    const json p = pipeline_with({{"url", "rtsp://h/"},
                                  {"username", {{"$secret", "u"}}},
                                  {"password", {{"$secret", "p"}}}},
                                 json::array({{{"kind", "capture_file"}, {"cfg", {{"a/b", {{"$secret", "p"}}}}}}}));
    const auto r = resolve_secrets(p, {{"u", "admin"}, {"p", "p@ss:w/d"}});
    EXPECT_EQ(r.pipeline["plugins"][0]["cfg"]["streams"][0]["username"], "admin");
    EXPECT_EQ(r.pipeline["plugins"][0]["cfg"]["streams"][0]["password"], "p@ss:w/d");
    EXPECT_EQ(r.pipeline["plugins"][0]["children"][0]["cfg"]["a/b"], "p@ss:w/d");
    EXPECT_EQ(r.secret_paths, (std::set<std::string>{"/plugins/0/cfg/streams/0/username",
                                                     "/plugins/0/cfg/streams/0/password",
                                                     "/plugins/0/children/0/cfg/a~1b"}));
    EXPECT_EQ(r.secret_values.size(), 3u);
}

TEST(WorkerConfig, ConfiguredAndLiteralPipelinesHashTheSame) {
    const auto cat = test_catalog();
    const json refs = pipeline_with({{"url", "rtsp://h/"}, {"password", {{"$secret", "p"}}}},
                                    json::array({{{"kind", "capture_file"}, {"cfg", {{"key", {{"$secret", "k"}}}}}}}));
    const auto r1 = resolve_secrets(refs, {{"p", "one"}, {"k", "key-one"}});
    const auto r2 = resolve_secrets(refs, {{"p", "two"}, {"k", "key-two"}});
    const json literal = pipeline_with({{"url", "rtsp://h/"}, {"password", "three"}},
                                       json::array({{{"kind", "capture_file"}, {"cfg", {{"key", "<secret>"}}}}}));

    const std::string h1 = pipeline_hash(r1.pipeline, cat, &r1.secret_paths);
    EXPECT_EQ(h1, pipeline_hash(r2.pipeline, cat, &r2.secret_paths));
    EXPECT_EQ(h1, pipeline_hash(literal, cat));
    // A secret at a key not marked secret (cfg.key) still stays out of the hash...
    EXPECT_NE(pipeline_hash(r1.pipeline, cat), h1);
    // ...and counts towards the fingerprint.
    EXPECT_NE(secrets_fingerprint(r1.pipeline, cat, "salt", &r1.secret_paths),
              secrets_fingerprint(r1.pipeline, cat, "salt"));
    EXPECT_NE(secrets_fingerprint(r1.pipeline, cat, "salt", &r1.secret_paths),
              secrets_fingerprint(r2.pipeline, cat, "salt", &r2.secret_paths));
}

TEST(Redactor, ReplacesSecretFormsAndUrlUserinfo) {
    auto& r = zm::Redactor::instance();
    r.setSecrets({"p@ss:w/d", "quo\"te\\x", "abc", ""});
    // p@ss:w/d: raw + percent-encoded (its JSON form is the raw one);
    // quo"te\x: raw + percent-encoded + JSON-escaped; "abc" is too short
    EXPECT_EQ(r.patternCount(), 5u);
    EXPECT_EQ(r.apply("login with p@ss:w/d failed"), "login with *** failed");
    EXPECT_EQ(r.apply("GET rtsp://admin:p%40ss%3Aw%2Fd@10.0.0.5/102"), "GET rtsp://***@10.0.0.5/102");
    // Raw strings with \" inside a macro argument break MSVC's legacy preprocessor.
    const std::string jsonErr = R"({"error":"bad key quo\"te\\x"})";
    EXPECT_EQ(r.apply(jsonErr), R"({"error":"bad key ***"})");
    EXPECT_EQ(r.apply("abc rtsp://u:other@h/"), "abc rtsp://***@h/");
    EXPECT_EQ(r.apply("p@ss:w/dp@ss:w/d"), "******");

    // StreamMetadata passes untouched: its base64 extradata must survive even if
    // a secret's characters occur in it. Other events are still redacted.
    const std::string meta = R"({"event":"StreamMetadata","media":"video","extradata":"AAp@ss:w/dAA"})";
    EXPECT_EQ(r.applyToEvent(meta), meta);
    EXPECT_EQ(r.applyToEvent(R"({"type":"motion","note":"p@ss:w/d"})"), R"({"type":"motion","note":"***"})");

    r.setSecrets({});
    EXPECT_EQ(r.patternCount(), 0u);
    EXPECT_EQ(r.apply("p@ss:w/d"), "p@ss:w/d");
}
