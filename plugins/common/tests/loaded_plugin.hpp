#pragma once
// loaded_plugin.hpp - a built plugin, loaded as zm-core loads it, with a stub host
// that keeps what the plugin logs and publishes. Give the test target
// TEST_CMAKE_BINARY_DIR and add_dependencies() on the plugin.
#include "zm/dl_compat.hpp"
#include "zm_plugin.h"

#include <cstring>
#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

struct LoadedPlugin {
    void* handle = nullptr;
    zm_plugin_t plugin{};
    zm_host_api_t host{};
    void (*cb)(void*, const char*) = nullptr;   // set while the plugin listens for events
    void* user = nullptr;
    std::mutex m;   // take it to read the next five while the plugin has threads running
    std::vector<nlohmann::json> published;
    std::string log;
    int warnings = 0;   // and errors
    std::size_t forwarded = 0;
    std::vector<zm_frame_hdr_t> sent;   // the forwarded frames' headers

    LoadedPlugin() = default;
    LoadedPlugin(const LoadedPlugin&) = delete;
    LoadedPlugin& operator=(const LoadedPlugin&) = delete;
    ~LoadedPlugin() { stop(); }

    bool load(const std::string& kind, const nlohmann::json& cfg) {
        const auto path = std::filesystem::path(TEST_CMAKE_BINARY_DIR) / "plugins" / kind / (kind + ZM_PLUGIN_EXT);
        handle = zm_dlopen(path.string().c_str());
        if (!handle) return false;
        const auto init = reinterpret_cast<void (*)(zm_plugin_t*)>(zm_dlsym(handle, "zm_plugin_init"));
        if (!init) return false;
        init(&plugin);
        host.log = [](void* h, zm_log_level_t level, const char* text) {
            std::lock_guard<std::mutex> lk(self(h)->m);
            if (level >= ZM_LOG_WARN) ++self(h)->warnings;
            self(h)->log += std::string(text) + "\n";
        };
        host.publish_evt = [](void* h, const char* event) {
            std::lock_guard<std::mutex> lk(self(h)->m);
            self(h)->published.push_back(nlohmann::json::parse(event));
        };
        host.on_frame = [](void* h, const void* frame, std::size_t size) {
            std::lock_guard<std::mutex> lk(self(h)->m);
            ++self(h)->forwarded;
            if (size >= sizeof(zm_frame_hdr_t)) std::memcpy(&self(h)->sent.emplace_back(), frame, sizeof(zm_frame_hdr_t));
        };
        host.subscribe_evt = [](void* h, void (*cb)(void*, const char*), void* user) -> void* {
            self(h)->cb = cb;
            self(h)->user = user;
            return h;
        };
        host.unsubscribe_evt = [](void* h, void*) { self(h)->cb = nullptr; };
        return plugin.start(&plugin, &host, this, cfg.dump().c_str()) == 0;
    }

    void stop() {
        if (!handle) return;
        if (plugin.instance) plugin.stop(&plugin);
        zm_dlclose(handle);
        handle = nullptr;
    }

    void send(const nlohmann::json& event) {
        if (cb) cb(user, event.dump().c_str());
    }

private:
    static LoadedPlugin* self(void* h) { return static_cast<LoadedPlugin*>(h); }
};
