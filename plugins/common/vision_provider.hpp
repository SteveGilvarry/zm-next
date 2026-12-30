#pragma once
// vision_provider.hpp: asks a vision model server about pictures.
//
// describe_vlm and llm_event_review both use it, from their own worker thread:
// ask() can take as long as the timeout plus the retries, so never call it from
// on_frame or an event callback. cancel() may be called from any thread and makes
// ask() return within about a second.
//
// Pictures go to the "local" provider unless the person picks another one.
//
// Keys come from the config (zm-api resolves api_key from its secrets), from a
// file or from an environment variable. A key goes in the request header and
// nowhere else: not in a log line, an event or an error text. Error texts from
// here hold only an HTTP status, a server's one-word error name and the address
// without its query.
//
// Header-only; needs libcurl. plugins/common/tests/test_vision_provider.cpp
// covers it against a fake server.

#include "vision_format.hpp"
#include "zm_plugin.h"   // ZM_LOG_*

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace zm::vision {

struct Settings {
    std::string plugin;                   // for log lines
    std::string provider = "local";
    std::string server_url;               // empty = the provider's own address
    std::string model;
    std::string local_model;              // the plugin's default; only ever used with "local"
    std::string api_key;
    std::string api_key_file;
    std::string api_key_env;
    long timeout_sec = 60;                // for one request
    bool reason_first = false;
    bool allow_data_collection = false;   // OpenRouter only
};

struct Answer {
    enum class Outcome {
        Ok,
        Refused,      // the model or the company declined
        Unreadable,   // cut off, or not in the format asked for
        Failed,       // not reached, not configured, over a limit, cancelled
    };
    Outcome outcome = Outcome::Failed;
    std::string text;    // the answer as written
    json data;           // with a schema: the members that match it; null when it wasn't JSON
    std::string error;   // safe to log and publish
    bool logged = false; // said already, or nothing to say: the caller has no need to log it
    bool ok() const { return outcome == Outcome::Ok; }
};

class IVisionProvider {
public:
    virtual ~IVisionProvider() = default;
    // `max_wait` bounds the time spent waiting between retries. 0 = no retry.
    virtual Answer ask(const Request& request, std::chrono::seconds max_wait) = 0;
    virtual void cancel() = 0;
    virtual std::string provider_id() const = 0;
    virtual std::string model() const = 0;
    virtual std::string address() const = 0;   // without user, password or query
    virtual std::string problem() const = 0;   // why it can't work as configured; empty = fine
};

namespace detail {

inline bool starts_with(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

inline std::string host_of(const std::string& url) {
    const size_t scheme = url.find("://");
    std::string rest = scheme == std::string::npos ? url : url.substr(scheme + 3);
    rest = rest.substr(0, rest.find_first_of("/?#"));
    const size_t at = rest.rfind('@');
    if (at != std::string::npos) rest = rest.substr(at + 1);
    if (!rest.empty() && rest[0] == '[') return rest.substr(0, rest.find(']') + 1);
    return rest.substr(0, rest.find(':'));
}

inline bool this_machine(const std::string& url) {
    const std::string h = host_of(url);
    return h == "localhost" || h == "127.0.0.1" || h == "[::1]";
}

// An address without the parts that can hold a password.
inline std::string display_url(std::string url) {
    url = url.substr(0, url.find_first_of("?#"));
    const size_t scheme = url.find("://");
    const size_t from = scheme == std::string::npos ? 0 : scheme + 3;
    const size_t at = url.substr(0, url.find('/', from)).rfind('@');
    if (at != std::string::npos && at >= from) url.erase(from, at + 1 - from);
    return url;
}

// Companies document a base address ending in /v1; accept that as well as the full one.
inline std::string full_url(const std::string& url, Format format) {
    if (format != Format::OpenAiChat) return url;
    std::string base = url;
    while (!base.empty() && base.back() == '/') base.pop_back();
    const bool is_base = base.size() > 3 && base.compare(base.size() - 3, 3, "/v1") == 0;
    return is_base ? base + "/chat/completions" : url;
}

// Reads the key from wherever the settings say. On a problem `key` is empty and
// the returned text says why, without any of the key.
inline std::string load_key(const Settings& s, std::string& key) {
    key = s.api_key;
    std::string from = "the API key";
    if (key.empty() && !s.api_key_file.empty()) {
        from = "the key in api_key_file";
        std::ifstream f(s.api_key_file, std::ios::binary);
        if (!f) return "can't read api_key_file";
        char buf[4097];
        f.read(buf, sizeof(buf));
        key.assign(buf, static_cast<size_t>(f.gcount()));
        if (key.empty()) return "api_key_file is empty or can't be read";
    } else if (key.empty() && !s.api_key_env.empty()) {
        from = "the key in the api_key_env variable";
        const char* v = std::getenv(s.api_key_env.c_str());
        if (!v || !*v) return "the variable named in api_key_env is not set";
        key = v;
    }
    const size_t first = key.find_first_not_of(" \t\r\n");
    key = first == std::string::npos ? "" : key.substr(first, key.find_last_not_of(" \t\r\n") - first + 1);
    // A line break here would add a header of its own to the request.
    const bool plain = std::all_of(key.begin(), key.end(), [](char c) { return c > ' ' && c < 0x7f; });
    if (!plain || key.size() > 4000) {
        key.clear();
        return from + " is not a single line of plain characters";
    }
    return {};
}

}  // namespace detail

class HttpVisionProvider : public IVisionProvider {
public:
    explicit HttpVisionProvider(Settings settings) : s_(std::move(settings)) {
        const Preset* p = find_preset(s_.provider);
        if (!p) {
            // Not "local" instead: that sends pictures somewhere the person didn't choose.
            problem_ = "unknown provider '" + s_.provider + "', use one of: ";
            for (const auto& known : presets())
                problem_ += (&known == &presets().front() ? "" : ", ") + std::string(known.name);
            return;
        }
        preset_ = *p;
        local_ = s_.provider == "local";
        if (s_.timeout_sec <= 0) s_.timeout_sec = 60;
        url_ = detail::full_url(s_.server_url.empty() ? preset_.url : s_.server_url, preset_.format);
        problem_ = check();
        // Nothing may leave with a setting missing, so don't keep the key either.
        if (!problem_.empty()) key_.clear();
    }

    std::string provider_id() const override { return s_.provider; }
    std::string model() const override { return s_.model; }
    std::string address() const override { return detail::display_url(url_); }
    std::string problem() const override { return problem_; }

    void cancel() override {
        cancelled_.store(true);
        { std::lock_guard<std::mutex> lk(m_); }
        cv_.notify_all();
    }

    Answer ask(const Request& request, std::chrono::seconds max_wait) override {
        if (!problem_.empty()) return failed(problem_);
        if (cancelled_.load()) return failed("stopped", /*logged=*/true);
        if (Clock::now() < paused_until_)
            return failed(pause_reason_ + ", not asking again for " +
                          std::to_string(seconds_left(paused_until_)) + " s", /*logged=*/true);
        Request r = request;
        if (!fit_pictures(r)) return failed("the picture is larger than " + s_.provider + " accepts");

        const auto deadline = Clock::now() + max_wait;
        Http h = post(r, compat_);
        if ((h.status == 400 || h.status == 422) && h.reply.kind == Reply::Kind::Error) h = without_options(r, h);

        for (int attempt = 1;; ++attempt) {
            if (cancelled_.load()) return failed("stopped", /*logged=*/true);
            if (!h.error.empty()) return failed(h.error);
            const bool resend = h.reply.code == "schema_enforcement_failed";
            if (!resend && !worth_retrying(h)) break;
            const auto wait = resend ? Seconds(0) : h.retry_after > Seconds(0) ? h.retry_after : Seconds(1 << (attempt - 1));
            if (attempt == 3 || Clock::now() + wait > deadline) {
                if (h.status == 429 || h.retry_after > Seconds(0))
                    pause(h, h.retry_after > Seconds(0) ? h.retry_after : Seconds(30));
                break;
            }
            ZM_LOG_INFO("%s: %s, trying again in %lld s", s_.plugin.c_str(), describe(h).c_str(),
                        static_cast<long long>(wait.count()));
            if (!sleep(wait)) return failed("stopped", /*logged=*/true);
            h = post(r, compat_);
        }
        return finish(r, h);
    }

private:
    using Clock = std::chrono::steady_clock;
    using Seconds = std::chrono::seconds;

    // What the server has turned out not to accept.
    struct Compat {
        bool schema = true;
        bool extras = true;
    };

    struct Http {
        long status = 0;
        Seconds retry_after{0};
        std::string should_retry;   // x-should-retry: "true", "false" or ""
        std::string error;          // no usable HTTP response, and why
        Reply reply;
    };

    std::string check() {
        std::string why = detail::load_key(s_, key_);
        if (!why.empty()) return why;
        if (url_.empty()) return "provider '" + s_.provider + "' needs a server address";
        const bool https = detail::starts_with(url_, "https://");
        if (!https && !detail::starts_with(url_, "http://")) return "the server address must start with http:// or https://";
        if (s_.model.empty() && local_) s_.model = s_.local_model;
        const bool company = !local_ && s_.provider != "custom";
        // "openai" with an address used to mean any server that speaks the OpenAI format.
        const std::string own_server =
            company && !s_.server_url.empty() ? "; for a server of your own use local or custom" : "";

        // The person chooses what they pay for, so there is no default model. A form can
        // leave the local default behind when they pick a company.
        if (s_.model.empty() || (company && s_.model == s_.local_model))
            return "provider '" + s_.provider + "' needs the name of a model that accepts pictures" + own_server;
        const bool plain_http = !https && !detail::this_machine(url_);
        if (company && plain_http) return "provider '" + s_.provider + "' needs an https:// address" + own_server;
        if (plain_http)
            ZM_LOG_WARN("%s: %s go to %s without encryption", s_.plugin.c_str(),
                        key_.empty() ? "pictures" : "pictures and the API key", address().c_str());
        if (local_) return {};
        if (s_.server_url.empty() && key_.empty()) return "provider '" + s_.provider + "' needs an API key";
        return {};
    }

    static Answer failed(std::string why, bool logged = false) {
        Answer a;
        a.error = std::move(why);
        a.logged = logged;
        return a;
    }

    static long long seconds_left(Clock::time_point t) {
        return std::max<long long>(1, std::chrono::duration_cast<Seconds>(t - Clock::now()).count() + 1);
    }

    std::string describe(const Http& h) const {
        std::string s = s_.provider + ": HTTP " + std::to_string(h.status);
        if (!h.reply.code.empty() && h.reply.code != std::to_string(h.status)) s += " " + h.reply.code;
        return s;
    }

    // The newest pictures matter most, so leave out the oldest until the rest fit.
    bool fit_pictures(Request& r) const {
        if (preset_.max_picture_bytes == 0) return true;
        size_t total = 0;
        for (const auto& p : r.pictures) total += p.jpeg_base64.size();
        while (total > preset_.max_picture_bytes && r.pictures.size() > 1) {
            total -= r.pictures.front().jpeg_base64.size();
            r.pictures.erase(r.pictures.begin());
        }
        return total <= preset_.max_picture_bytes;
    }

    // A 400 may only mean that this server or model doesn't take the schema or the
    // reasoning switch. Try once without each, and remember what worked.
    Http without_options(const Request& r, const Http& first) {
        if (Clock::now() < no_probe_until_) return first;
        const bool schema = compat_.schema && !r.schema.is_null();
        const bool extras = compat_.extras && preset_.reasoning != Reasoning::None &&
                            (!s_.reason_first || preset_.reasoning == Reasoning::TemplateKwarg);
        std::vector<Compat> tries;
        if (schema) tries.push_back({false, compat_.extras});
        if (extras) tries.push_back({compat_.schema, false});
        if (schema && extras) tries.push_back({false, false});
        for (const Compat& c : tries) {
            Http h = post(r, c);
            if (cancelled_.load() || !h.error.empty()) return h;
            if (h.status == 400 || h.status == 422) continue;
            if (h.status >= 200 && h.status < 300) {
                compat_ = c;
                ZM_LOG_INFO("%s: %s does not accept %s; going on without", s_.plugin.c_str(), s_.provider.c_str(),
                            c.schema ? "the reasoning setting" : c.extras ? "structured output"
                                     : "structured output or the reasoning setting");
            }
            return h;
        }
        no_probe_until_ = Clock::now() + std::chrono::minutes(10);
        return first;
    }

    static bool out_of_credit(const Http& h) {
        const std::string& c = h.reply.code;
        return h.status == 402 || c == "insufficient_quota" || c == "quota_exceeded" || c == "billing_error";
    }

    static bool worth_retrying(const Http& h) {
        if (h.reply.kind != Reply::Kind::Error || h.should_retry == "false" || out_of_credit(h)) return false;
        // OpenRouter puts a host's status in the body of a 200 response.
        const long status = h.status >= 400 ? h.status : std::strtol(h.reply.code.c_str(), nullptr, 10);
        return h.should_retry == "true" || status == 408 || status == 409 || status == 429 || status >= 500;
    }

    void pause(const Http& h, Seconds wait) {
        wait = std::min(wait, Seconds(3600));
        paused_until_ = Clock::now() + wait;
        pause_reason_ = describe(h);
        const auto seconds = static_cast<long long>(wait.count());
        // A wrong key is tried again every minute, but one warning is enough.
        if (pause_reason_ == warned_) {
            ZM_LOG_DEBUG("%s: %s, not asking again for %lld s", s_.plugin.c_str(), pause_reason_.c_str(), seconds);
            return;
        }
        warned_ = pause_reason_;
        ZM_LOG_WARN("%s: %s, not asking again for %lld s", s_.plugin.c_str(), pause_reason_.c_str(), seconds);
    }

    Answer finish(const Request& r, const Http& h) {
        Answer a;
        if (h.reply.kind != Reply::Kind::Error) warned_.clear();
        switch (h.reply.kind) {
            case Reply::Kind::Refused:
                a.outcome = Answer::Outcome::Refused;
                a.error = s_.provider + ": the model declined to answer";
                return a;
            case Reply::Kind::Error:
                // A wrong key, model or an empty account won't mend itself in seconds.
                if (Clock::now() >= paused_until_ &&
                    (h.status == 401 || h.status == 403 || h.status == 404 || h.status == 429 || out_of_credit(h)))
                    pause(h, Seconds(60));
                a.error = describe(h);
                a.logged = Clock::now() < paused_until_;
                return a;
            case Reply::Kind::Unreadable:
                a.outcome = Answer::Outcome::Unreadable;
                a.error = s_.provider + ": could not read the answer" +
                          (h.reply.code.empty() ? "" : " (" + h.reply.code + ")");
                return a;
            case Reply::Kind::CutOff:
            case Reply::Kind::Text:
                break;
        }
        a.text = h.reply.text;
        const bool cut_off = h.reply.kind == Reply::Kind::CutOff;
        if (!r.schema.is_null()) {
            const json found = find_json_object(a.text);
            if (found.is_object()) a.data = valid_members(found, r.schema);
            // Half a JSON object is no use to anyone; prose still is.
            if (a.data.is_null() ? a.text.find('{') != std::string::npos : a.data.empty()) {
                a.outcome = Answer::Outcome::Unreadable;
                a.error = s_.provider + (cut_off ? ": the answer was cut off" : ": the answer was not in the form asked for");
                return a;
            }
        }
        if (a.text.empty()) {
            a.outcome = Answer::Outcome::Unreadable;
            a.error = s_.provider + ": the answer was cut off before it started";
            return a;
        }
        a.outcome = Answer::Outcome::Ok;
        return a;
    }

    bool sleep(Seconds d) {
        std::unique_lock<std::mutex> lk(m_);
        return !cv_.wait_for(lk, d, [this] { return cancelled_.load(); });
    }

    // --- libcurl -----------------------------------------------------------

    static constexpr size_t kMaxResponse = 4 * 1024 * 1024;

    static size_t on_body(char* p, size_t size, size_t n, void* user) {
        auto* out = static_cast<std::string*>(user);
        if (out->size() + size * n > kMaxResponse) return 0;
        out->append(p, size * n);
        return size * n;
    }

    static size_t on_header(char* p, size_t size, size_t n, void* user) {
        std::string line(p, size * n);
        std::transform(line.begin(), line.end(), line.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        if (detail::starts_with(line, "x-should-retry:"))
            static_cast<Http*>(user)->should_retry =
                line.find("false") != std::string::npos ? "false" : line.find("true") != std::string::npos ? "true" : "";
        return size * n;
    }

    static int on_progress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        return static_cast<HttpVisionProvider*>(user)->cancelled_.load() ? 1 : 0;
    }

    Http post(const Request& r, const Compat& c) {
        Http out;
        BodyOptions o;
        o.model = s_.model;
        o.reason_first = s_.reason_first;
        o.allow_data_collection = s_.allow_data_collection;
        o.send_schema = c.schema;
        o.send_extras = c.extras;
        const std::string body = build_body(preset_, r, o).dump(-1, ' ', false, json::error_handler_t::replace);

        CURL* curl = curl_easy_init();
        if (!curl) {
            out.error = "curl could not start";
            return out;
        }
        curl_slist* headers = curl_slist_append(nullptr, "Content-Type: application/json");
        headers = curl_slist_append(headers, "Expect:");
        if (!key_.empty()) headers = curl_slist_append(headers, (preset_.key_header + key_).c_str());
        if (preset_.format == Format::Anthropic) headers = curl_slist_append(headers, "anthropic-version: 2026-10-21");

        std::string response;
        curl_easy_setopt(curl, CURLOPT_URL, url_.c_str());
#if LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);   // a redirect would take the key and pictures along
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);         // this is a multi-threaded process
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_body);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, on_header);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &out);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, on_progress);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, this);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, s_.timeout_sec);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);

        const CURLcode rc = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out.status);
        curl_off_t retry_after = 0;   // from seconds or a date
        curl_easy_getinfo(curl, CURLINFO_RETRY_AFTER, &retry_after);
        out.retry_after = Seconds(retry_after);
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);

        if (rc == CURLE_WRITE_ERROR) {
            out.error = s_.provider + ": the response was too large";
        } else if (rc != CURLE_OK) {
            out.error = s_.provider + ": " + curl_easy_strerror(rc) + " (" + address() + ")";
        } else {
            // A server that echoes the key back must not get it into an event.
            if (key_.size() >= 8)
                for (size_t at = 0; (at = response.find(key_, at)) != std::string::npos;) response.replace(at, key_.size(), "***");
            out.reply = parse_reply(preset_.format, out.status, response);
        }
        return out;
    }

    Settings s_;
    Preset preset_{};
    bool local_ = true;
    std::string url_;
    std::string key_;
    std::string problem_;

    // Used by the thread that calls ask() only.
    Compat compat_;
    Clock::time_point no_probe_until_{};
    Clock::time_point paused_until_{};
    std::string pause_reason_;
    std::string warned_;   // the last pause warned about; empty once an answer has come

    std::atomic<bool> cancelled_{false};
    std::mutex m_;
    std::condition_variable cv_;
};

inline std::unique_ptr<IVisionProvider> make_provider(Settings settings) {
    return std::make_unique<HttpVisionProvider>(std::move(settings));
}

}  // namespace zm::vision
