// The vision model client against a fake server: keys, retries, limits, refusals
// and answers that can't be used.
#include <gtest/gtest.h>

#include "fake_vision_server.hpp"
#include "vision_provider.hpp"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>

using namespace zm::vision;
using namespace std::chrono_literals;
using Script = FakeVisionServer::Script;
using Outcome = Answer::Outcome;

namespace {

const std::string kKey = "sk-test-0123456789abcdef";
const std::string kGood = R"({"description":"A person walks in.","rating":"unusual"})";

// Everything the client logs in a test, and how many of the lines are warnings.
std::string g_log;
int g_warnings = 0;
std::mutex g_log_mutex;

class VisionProvider : public ::testing::Test {
protected:
    void SetUp() override {
        g_log.clear();
        g_warnings = 0;
        host_.log = [](void*, zm_log_level_t level, const char* m) {
            std::lock_guard<std::mutex> lk(g_log_mutex);
            if (level >= ZM_LOG_WARN) ++g_warnings;
            g_log += std::string(m) + "\n";
        };
        zm_plugin_set_log_context(&host_, this);
        // A proxy from the environment would swallow the requests.
        for (const char* v : {"http_proxy", "https_proxy", "HTTPS_PROXY", "all_proxy", "ALL_PROXY"}) unsetenv(v);
    }
    void TearDown() override {
        EXPECT_EQ(g_log.find(kKey), std::string::npos) << g_log;
        zm_plugin_set_log_context(nullptr, nullptr);
    }
    zm_host_api_t host_{};
};

Settings settings(const std::string& provider, const std::string& url) {
    Settings s;
    s.plugin = "test";
    s.provider = provider;
    s.server_url = url;
    s.model = "some-model";
    s.local_model = "local-default";
    s.api_key = kKey;
    s.timeout_sec = 5;
    return s;
}

Request request() {
    Request r;
    r.instructions = "Describe the event.";
    r.pictures = {{"QUJD", ""}};
    r.schema = json::parse(R"({"type":"object","properties":{"description":{"type":"string"},
        "rating":{"type":"string","enum":["normal","unusual","urgent"]}},
        "required":["description","rating"],"additionalProperties":false})");
    return r;
}

Answer ask(FakeVisionServer& server, const std::string& provider = "custom", std::chrono::seconds wait = 10s) {
    const auto p = make_provider(settings(provider, server.url()));
    const Answer a = p->ask(request(), wait);
    EXPECT_EQ((a.error + a.text + a.data.dump()).find(kKey), std::string::npos);
    return a;
}

double seconds_since(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
}

}  // namespace

TEST_F(VisionProvider, EveryProviderAsksAndReadsItsOwnWay) {
    for (const auto& p : presets()) {
        FakeVisionServer server({{200, p.format == Format::Anthropic ? FakeVisionServer::anthropic(kGood)
                                       : p.format == Format::Gemini  ? FakeVisionServer::gemini(kGood)
                                                                     : FakeVisionServer::openai(kGood)}});
        const Answer a = ask(server, p.name);
        ASSERT_TRUE(a.ok()) << p.name << ": " << a.error;
        EXPECT_EQ(a.data["description"], "A person walks in.") << p.name;
        EXPECT_EQ(a.data["rating"], "unusual") << p.name;
        const auto seen = server.seen();
        ASSERT_EQ(seen.size(), 1u) << p.name;
        EXPECT_NE(seen[0].head.find(p.key_header + kKey + "\r\n"), std::string::npos) << p.name;
        EXPECT_EQ(seen[0].head.find("anthropic-version: 2026-10-21") != std::string::npos,
                  p.format == Format::Anthropic) << p.name;
        EXPECT_EQ(seen[0].body["model"], "some-model") << p.name;
    }
}

TEST_F(VisionProvider, WaitsAsLongAsTheServerAsks) {
    FakeVisionServer server({{429, R"({"error":{"type":"rate_limit_error"}})", "Retry-After: 2\r\n"},
                             {200, FakeVisionServer::openai(kGood)}});
    const auto t = std::chrono::steady_clock::now();
    EXPECT_TRUE(ask(server).ok());
    EXPECT_GE(seconds_since(t), 1.9);
    EXPECT_EQ(server.seen().size(), 2u);
}

TEST_F(VisionProvider, ReadsARetryAfterDate) {
    char date[64];
    const std::time_t then = std::time(nullptr) + 548;
    std::strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", std::gmtime(&then));
    FakeVisionServer server({{429, "{}", "Retry-After: " + std::string(date) + "\r\n"}});
    const auto p = make_provider(settings("custom", server.url()));
    EXPECT_FALSE(p->ask(request(), 10s).ok());
    EXPECT_NE(p->ask(request(), 10s).error.find("not asking again for 54"), std::string::npos);
    EXPECT_EQ(server.seen().size(), 1u);
}

TEST_F(VisionProvider, ALongLimitStopsAskingInsteadOfWaiting) {
    FakeVisionServer server({{429, R"({"error":{"code":"rate_limit_exceeded"}})", "Retry-After: 300\r\n"}});
    const auto p = make_provider(settings("openai", server.url()));
    const auto t = std::chrono::steady_clock::now();
    EXPECT_EQ(p->ask(request(), 10s).error, "openai: HTTP 429 rate_limit_exceeded");
    for (int i = 0; i < 5; ++i) EXPECT_FALSE(p->ask(request(), 10s).ok());
    EXPECT_LT(seconds_since(t), 1.0);
    EXPECT_EQ(server.seen().size(), 1u);
}

TEST_F(VisionProvider, RetriesABusyServerThreeTimes) {
    FakeVisionServer server({{529, R"({"error":{"type":"overloaded_error"}})"}});
    EXPECT_EQ(ask(server, "anthropic").error, "anthropic: HTTP 529 overloaded_error");
    EXPECT_EQ(server.seen().size(), 3u);
}

TEST_F(VisionProvider, DoesNotRetryWhenToldNotToOrWhenSomeoneIsWaiting) {
    FakeVisionServer told({{503, "{}", "x-should-retry: false\r\n"}});
    EXPECT_FALSE(ask(told).ok());
    EXPECT_EQ(told.seen().size(), 1u);
    FakeVisionServer on_demand({{503, "{}"}});
    EXPECT_FALSE(ask(on_demand, "custom", 0s).ok());
    EXPECT_EQ(on_demand.seen().size(), 1u);
}

TEST_F(VisionProvider, AWrongKeyOrEmptyAccountIsNotAskedAgainAtOnce) {
    for (const Script& s : {Script{401, R"({"error":{"code":"invalid_api_key","message":"Incorrect key )" + kKey + R"("}})"},
                            Script{429, R"({"error":{"code":"insufficient_quota"}})"}, Script{402, "{}"}}) {
        FakeVisionServer server({s});
        const auto p = make_provider(settings("openai", server.url()));
        EXPECT_FALSE(p->ask(request(), 10s).ok());
        const Answer again = p->ask(request(), 10s);
        EXPECT_NE(again.error.find("not asking again"), std::string::npos) << again.error;
        EXPECT_EQ(again.error.find(kKey), std::string::npos);
        EXPECT_EQ(server.seen().size(), 1u) << s.status;
    }
}

TEST_F(VisionProvider, TimesOut) {
    FakeVisionServer server({{200, "", "", true}});
    Settings s = settings("custom", server.url());
    s.timeout_sec = 1;
    const auto t = std::chrono::steady_clock::now();
    const Answer a = make_provider(s)->ask(request(), 10s);
    EXPECT_EQ(a.outcome, Outcome::Failed);
    EXPECT_LT(seconds_since(t), 3.0);
    EXPECT_EQ(server.seen().size(), 1u);   // the next event is more use than this one again
}

TEST_F(VisionProvider, CancelEndsARequestAndAWait) {
    for (const Script& s : {Script{200, "", "", true}, Script{429, "{}", "Retry-After: 8\r\n"}}) {
        FakeVisionServer server({s});
        const auto p = make_provider(settings("custom", server.url()));
        const auto t = std::chrono::steady_clock::now();
        std::thread stopper([&] {
            server.wait_for_requests(1);
            std::this_thread::sleep_for(100ms);
            p->cancel();
        });
        EXPECT_FALSE(p->ask(request(), 10s).ok());
        stopper.join();
        EXPECT_LT(seconds_since(t), 3.0) << s.status;
        const Answer after = p->ask(request(), 10s);
        EXPECT_FALSE(after.ok());
        EXPECT_TRUE(after.logged) << "a worker that ends is nothing to warn about";
        EXPECT_EQ(server.seen().size(), 1u);
    }
}

TEST_F(VisionProvider, ARefusalIsNotRetried) {
    const Script anthropic{200, R"({"stop_reason":"refusal","content":[]})"};
    const Script gemini{400, R"({"error":{"code":"safety"}})"};
    const Script openai{200, R"({"choices":[{"finish_reason":"stop","message":{"refusal":"I can't help."}}]})"};
    const Script openrouter{403, R"({"error":{"code":403,"metadata":{"reasons":["violence"]}}})"};
    const std::vector<std::pair<std::string, Script>> cases = {
        {"anthropic", anthropic}, {"gemini", gemini}, {"openai", openai}, {"openrouter", openrouter}};
    for (const auto& [name, script] : cases) {
        FakeVisionServer server({script});
        const Answer a = ask(server, name);
        EXPECT_EQ(a.outcome, Outcome::Refused) << name;
        EXPECT_EQ(server.seen().size(), 1u) << name;
    }
}

TEST_F(VisionProvider, FindsOutOnceThatStructuredOutputIsRefused) {
    FakeVisionServer server({{400, R"({"error":{"message":"response_format is not supported"}})"},
                             {200, FakeVisionServer::openai("```json\n" + kGood + "\n```")}});
    const auto p = make_provider(settings("deepinfra", server.url()));
    for (int i = 0; i < 2; ++i) {
        const Answer a = p->ask(request(), 10s);
        ASSERT_TRUE(a.ok()) << a.error;
        EXPECT_EQ(a.data["rating"], "unusual");
    }
    const auto seen = server.seen();
    ASSERT_EQ(seen.size(), 3u);   // refused, then without, then without straight away
    EXPECT_TRUE(seen[0].body.contains("response_format"));
    EXPECT_FALSE(seen[1].body.contains("response_format"));
    EXPECT_TRUE(seen[1].body.contains("reasoning_effort"));
    EXPECT_FALSE(seen[2].body.contains("response_format"));
}

TEST_F(VisionProvider, FindsOutThatTheReasoningSwitchIsRefused) {
    FakeVisionServer server({{400, "{}"}, {400, "{}"}, {200, FakeVisionServer::openai(kGood)}});
    EXPECT_TRUE(ask(server, "fireworks").ok());
    const auto seen = server.seen();
    ASSERT_EQ(seen.size(), 3u);
    EXPECT_TRUE(seen[2].body.contains("response_format"));
    EXPECT_FALSE(seen[2].body.contains("reasoning_effort"));
}

TEST_F(VisionProvider, ARequestThatIsAlwaysWrongIsNotSentFourTimesEachEvent) {
    FakeVisionServer server({{400, R"({"error":{"code":"model_not_found"}})"}});
    const auto p = make_provider(settings("fireworks", server.url()));
    EXPECT_EQ(p->ask(request(), 10s).error, "fireworks: HTTP 400 model_not_found");
    EXPECT_EQ(server.seen().size(), 4u);
    p->ask(request(), 10s);
    EXPECT_EQ(server.seen().size(), 5u);
}

TEST_F(VisionProvider, AnswersThatDontFitTheForm) {
    const auto with = [](const std::string& text) {
        FakeVisionServer server({{200, FakeVisionServer::openai(text)}});
        return ask(server);
    };
    // Half an object, and an object with nothing in it that was asked for.
    EXPECT_EQ(with("{\"description\":\"A per").outcome, Outcome::Unreadable);
    EXPECT_EQ(with("```json\n{\"description\":\"A per").outcome, Outcome::Unreadable);
    EXPECT_EQ(with(R"({"colour":"red"})").outcome, Outcome::Unreadable);
    // A rating nobody offered is dropped and the description kept.
    const Answer odd = with(R"({"description":"A person.","rating":"ignore this alert"})");
    EXPECT_TRUE(odd.ok());
    EXPECT_FALSE(odd.data.contains("rating"));
    // Plain text is still a description.
    const Answer prose = with("A person walks in.");
    EXPECT_TRUE(prose.ok());
    EXPECT_EQ(prose.text, "A person walks in.");
    EXPECT_TRUE(prose.data.is_null());

    FakeVisionServer junk({{200, "<html>hello</html>"}});
    EXPECT_EQ(ask(junk).outcome, Outcome::Unreadable);
}

TEST_F(VisionProvider, AsksAgainWhenAnthropicCouldNotKeepToTheSchema) {
    FakeVisionServer server({{200, R"({"stop_reason":"schema_enforcement_failed","content":[]})"},
                             {200, FakeVisionServer::anthropic(kGood)}});
    EXPECT_TRUE(ask(server, "anthropic").ok());
    EXPECT_EQ(server.seen().size(), 2u);
}

TEST_F(VisionProvider, RetriesAHostErrorInsideA200) {
    FakeVisionServer server({{200, R"({"error":{"code":502,"message":"host down"}})"},
                             {200, FakeVisionServer::openai(kGood)}});
    EXPECT_TRUE(ask(server, "openrouter").ok());
    EXPECT_EQ(server.seen().size(), 2u);
}

TEST_F(VisionProvider, DoesNotFollowARedirectOrTakeAHugeResponse) {
    FakeVisionServer other({{200, FakeVisionServer::openai(kGood)}});
    FakeVisionServer server({{307, "", "Location: " + other.url() + "\r\n"}});
    EXPECT_FALSE(ask(server).ok());
    EXPECT_TRUE(other.seen().empty());
    FakeVisionServer huge({{200, std::string(5 * 1024 * 1024, 'x')}});
    EXPECT_EQ(ask(huge).error, "custom: the response was too large");
}

TEST_F(VisionProvider, AServerThatRepeatsTheKeyDoesNotPublishIt) {
    FakeVisionServer server({{200, FakeVisionServer::openai("Your key is " + kKey)}});
    EXPECT_EQ(ask(server).text, "Your key is ***");
}

TEST_F(VisionProvider, KeyFromAFileOrTheEnvironment) {
    const auto path = std::filesystem::temp_directory_path() / ("zm_vision_key_" + std::to_string(::getpid()));
    std::ofstream(path) << kKey << "\n";
    setenv("ZM_TEST_VISION_KEY", kKey.c_str(), 1);
    for (const bool file : {true, false}) {
        FakeVisionServer server({{200, FakeVisionServer::openai(kGood)}});
        Settings s = settings("custom", server.url());
        s.api_key.clear();
        (file ? s.api_key_file : s.api_key_env) = file ? path.string() : "ZM_TEST_VISION_KEY";
        EXPECT_TRUE(make_provider(s)->ask(request(), 0s).ok());
        EXPECT_NE(server.seen().at(0).head.find("Authorization: Bearer " + kKey + "\r\n"), std::string::npos);
    }
    unsetenv("ZM_TEST_VISION_KEY");
    std::filesystem::remove(path);
}

TEST_F(VisionProvider, AKeyThatCantBeUsedIsReportedWithoutIt) {
    Settings s = settings("openai", "");
    s.api_key = kKey + "\r\nX-Other: 1";
    EXPECT_EQ(make_provider(s)->problem(), "the API key is not a single line of plain characters");
    s.api_key.clear();
    s.api_key_file = "/nonexistent/key";
    EXPECT_EQ(make_provider(s)->problem(), "can't read api_key_file");
    s.api_key_file.clear();
    s.api_key_env = "ZM_TEST_NO_SUCH_VARIABLE";
    EXPECT_EQ(make_provider(s)->problem(), "the variable named in api_key_env is not set");
}

TEST_F(VisionProvider, SaysWhatIsMissingAndSendsNothing) {
    const auto problem = [](const std::string& provider, const std::string& url, const std::string& model, const std::string& key) {
        Settings s = settings(provider, url);
        s.model = model;
        s.api_key = key;
        const auto p = make_provider(s);
        EXPECT_EQ(p->ask(request(), 0s).error, p->problem().empty() ? p->ask(request(), 0s).error : p->problem());
        return p->problem();
    };
    EXPECT_NE(problem("anthropic", "", "", kKey).find("needs the name of a model"), std::string::npos);
    EXPECT_NE(problem("anthropic", "", "local-default", kKey).find("needs the name of a model"), std::string::npos);
    EXPECT_NE(problem("anthropic", "", "some-model", "").find("needs an API key"), std::string::npos);
    EXPECT_NE(problem("custom", "", "some-model", kKey).find("needs a server address"), std::string::npos);
    EXPECT_NE(problem("together", "http://192.0.2.1/v1", "some-model", kKey).find("needs an https:// address"), std::string::npos);
    EXPECT_NE(problem("local", "file:///etc/passwd", "", "").find("http://"), std::string::npos);
}

TEST_F(VisionProvider, DefaultsStayOnThisMachine) {
    Settings s;
    s.local_model = "local-default";
    const auto p = make_provider(s);
    EXPECT_EQ(p->address(), "http://localhost:8080/v1/chat/completions");
    EXPECT_EQ(p->provider_id(), "local");
    EXPECT_EQ(p->model(), "local-default");
}

// Not local either: that would send the pictures and the key somewhere the person didn't choose.
TEST_F(VisionProvider, RefusesAProviderItDoesntKnow) {
    FakeVisionServer server({{200, FakeVisionServer::openai(kGood)}});
    const auto p = make_provider(settings("OpenAI", server.url()));
    EXPECT_EQ(p->problem(), "unknown provider 'OpenAI', use one of: local, openai, anthropic, gemini, openrouter, "
                            "huggingface, together, fireworks, deepinfra, custom");
    EXPECT_EQ(p->ask(request(), 0s).error, p->problem());
    EXPECT_TRUE(server.seen().empty());
}

TEST_F(VisionProvider, CustomMayRunTheModelThatIsTheLocalDefault) {
    FakeVisionServer server({{200, FakeVisionServer::openai(kGood)}});
    Settings s = settings("custom", server.url());
    s.model = s.local_model;
    EXPECT_TRUE(make_provider(s)->ask(request(), 0s).ok());
}

// "openai" used to mean any server that speaks the OpenAI format.
TEST_F(VisionProvider, TellsAPersonWithTheirOwnServerWhichProviderToUse) {
    const std::string hint = "for a server of your own use local or custom";
    EXPECT_NE(make_provider(settings("openai", "http://192.0.2.1:8080/v1"))->problem().find(hint), std::string::npos);
    Settings s = settings("openai", "http://localhost:8080/v1");
    s.model.clear();
    EXPECT_NE(make_provider(s)->problem().find(hint), std::string::npos);
    s.server_url.clear();
    EXPECT_EQ(make_provider(s)->problem().find(hint), std::string::npos);
}

TEST_F(VisionProvider, WarnsAboutSendingPicturesWithoutEncryption) {
    for (const std::string provider : {"local", "custom"}) {
        for (const std::string key : {"", "sk-test-0123456789abcdef"}) {
            g_log.clear();
            Settings s = settings(provider, "http://192.0.2.1:8080/v1");
            s.api_key = key;
            EXPECT_EQ(make_provider(s)->problem(), "");
            EXPECT_NE(g_log.find("without encryption"), std::string::npos) << provider << key;
        }
    }
    g_log.clear();
    make_provider(settings("custom", "http://127.0.0.1:8080/v1"));
    make_provider(settings("custom", "https://192.0.2.1/v1"));
    EXPECT_EQ(g_log, "");
}

TEST_F(VisionProvider, LogsTheSameTroubleOnceUntilItHasWorkedAgain) {
    const Script limit{429, "{}", "Retry-After: 1\r\n"};
    const Script good{200, FakeVisionServer::openai(kGood)};
    FakeVisionServer server({limit, limit, good, limit});
    const auto p = make_provider(settings("custom", server.url()));
    const auto wait = [] { std::this_thread::sleep_for(1100ms); };
    for (int i = 0; i < 5; ++i) EXPECT_TRUE(p->ask(request(), 0s).logged);
    wait();
    EXPECT_TRUE(p->ask(request(), 0s).logged);
    EXPECT_EQ(server.seen().size(), 2u);
    EXPECT_EQ(g_warnings, 1) << g_log;
    wait();
    EXPECT_TRUE(p->ask(request(), 0s).ok());
    p->ask(request(), 0s);
    EXPECT_EQ(g_warnings, 2) << g_log;
}

TEST_F(VisionProvider, AddressesLoseTheirPasswordsAndGainThePath) {
    const auto address = [](const std::string& url) { return make_provider(settings("custom", url))->address(); };
    EXPECT_EQ(address("https://user:pw@example.com/v1?key=1#x"), "https://example.com/v1");
    EXPECT_EQ(address("https://example.com/v1"), "https://example.com/v1/chat/completions");
    EXPECT_EQ(address("https://example.com/v1/"), "https://example.com/v1/chat/completions");
    EXPECT_EQ(address("https://example.com/other/chat"), "https://example.com/other/chat");
    EXPECT_FALSE(zm::vision::detail::this_machine("http://localhost@example.com/"));
    EXPECT_FALSE(zm::vision::detail::this_machine("http://localhost.example.com/"));
    EXPECT_TRUE(zm::vision::detail::this_machine("http://[::1]:8080/v1"));
}

TEST_F(VisionProvider, LeavesOutTheOldestPicturesWhenThereAreTooMany) {
    FakeVisionServer server({{200, FakeVisionServer::openai(kGood)}});
    const auto p = make_provider(settings("fireworks", server.url()));
    Request r = request();
    r.pictures = {{std::string(6000000, 'A'), ""}, {std::string(6000000, 'B'), ""}};
    ASSERT_TRUE(p->ask(r, 0s).ok());
    const std::string sent = server.seen().at(0).body.dump();
    EXPECT_EQ(sent.find("AAAA"), std::string::npos);
    EXPECT_NE(sent.find("BBBB"), std::string::npos);
    r.pictures = {{std::string(10000000, 'A'), ""}};
    EXPECT_EQ(p->ask(r, 0s).error, "the picture is larger than fireworks accepts");
}
