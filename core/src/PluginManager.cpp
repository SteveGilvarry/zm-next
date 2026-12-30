// PluginManager implements dynamic loading of C plugins via C ABI

// filepath: /Users/stevengilvarry/Code/zm-next/core/src/PluginManager.cpp
#include "zm/PluginManager.hpp"
#include "zm_plugin.h"
#include "zm/EventBus.hpp"
#include "zm/Redactor.hpp"
#include "zm/StageRunner.hpp"
#include "zm/WorkerLink.hpp"
#include <cctype>
#include <iostream>
#include <nlohmann/json.hpp>
#include <cstring>
#include <filesystem>
#include <string>

#include "zm/dl_compat.hpp"   // zm_dlopen/zm_dlsym/zm_dlclose/zm_dlerror

// Global host API for v1 plugins
// Route plugin logs to stdout so VS Code Debug Console can capture them
extern "C" void host_log(void* /*host_ctx*/, zm_log_level_t level, const char* msg) {
    const char* lvl = "INFO";
    if (level == ZM_LOG_DEBUG) lvl = "DEBUG";
    else if (level == ZM_LOG_WARN) lvl = "WARN";
    else if (level == ZM_LOG_ERROR) lvl = "ERROR";
    std::cout << "[PLUGIN][" << lvl << "] "
              << (msg ? zm::Redactor::instance().apply(msg) : std::string("(null)")) << std::endl;
}
// Routes a plugin's output frame to its downstream stages. host_ctx is the
// plugin's StageRunner; forwarding copies the frame into each child stage's
// bounded queue (which runs on its own thread), so stages are decoupled.
extern "C" void chain_on_frame(void* host_ctx, const void* buf, size_t size) {
    if (!host_ctx) return;
    static_cast<zm::StageRunner*>(host_ctx)->forwardToChildren(buf, size);
}

// Host-backed event subscription so plugins reliably reach the host's single
// EventBus instance across the dlopen boundary (a plugin calling
// EventBus::instance() in its own .dylib would get a separate instance).
extern "C" void* host_subscribe_evt(void* /*host_ctx*/,
                                    void (*cb)(void* user, const char* json_event),
                                    void* user) {
    auto id = zm::EventBus::instance().subscribe(
        "plugin_event",
        [cb, user](const std::string& m) { cb(user, m.c_str()); });
    return reinterpret_cast<void*>(static_cast<uintptr_t>(id));
}
extern "C" void host_unsubscribe_evt(void* /*host_ctx*/, void* handle) {
    zm::EventBus::instance().unsubscribe(
        "plugin_event",
        static_cast<zm::EventBus::SubscriptionId>(reinterpret_cast<uintptr_t>(handle)));
}

// Plugin events pass the redactor before any subscriber (other plugins, the
// worker link) sees them.
extern "C" void host_publish_evt(void* /*host_ctx*/, const char* json_event) {
    if (!json_event) return;
    zm::EventBus::instance().publish("plugin_event", zm::Redactor::instance().applyToEvent(json_event));
}

extern "C" void host_frame_analysed(void* host_ctx) {
    if (host_ctx) static_cast<zm::StageRunner*>(host_ctx)->countAnalysed();
}

zm_host_api_t gHost = {
    /* log */ host_log,
    /* publish_evt */ host_publish_evt,
    /* on_frame        */ chain_on_frame,
    /* subscribe_evt   */ host_subscribe_evt,
    /* unsubscribe_evt */ host_unsubscribe_evt,
    /* frame_analysed  */ host_frame_analysed,
    /* reserved        */ {nullptr}
};

namespace zm {

PluginManager::PluginManager() {}

PluginManager::~PluginManager() {
    for (auto &handle : handles_) {
        zm_dlclose(handle);
    }
}


// Legacy: load a single plugin (for tests)
bool PluginManager::loadPlugin(const std::string &path) {
    void *handle = zm_dlopen(path.c_str());
    if (!handle) {
        std::cerr << "Failed to load plugin: " << zm_dlerror() << std::endl;
        return false;
    }
    handles_.push_back(handle);
    return true;
}

// Load a pipeline: vector of PluginConfig (path, config_json)
bool PluginManager::loadPipeline(const std::vector<PluginConfig>& pipeline, std::string* error) {
    pipeline_.clear();
    // The libraries opened before the one that failed stay mapped, as every
    // pipeline library does (none is closed when a pipeline stops either).
    auto fail = [&](const std::string& why) {
        std::cerr << "[PluginManager] ERROR: " << why << std::endl;
        if (error) *error = why;
        pipeline_.clear();
        return false;
    };
    for (const auto& pcfg : pipeline) {
        const std::string file = std::filesystem::path(pcfg.path).filename().string();
        void* handle = zm_dlopen(pcfg.path.c_str());
        if (!handle) {
            std::string why = zm_dlerror();   // Windows ends its message with a line break
            while (!why.empty() && std::isspace(static_cast<unsigned char>(why.back()))) why.pop_back();
            return fail(file + " could not be loaded: " + why + " (" + pcfg.path + ")");
        }
        using init_fn_t = void(*)(zm_plugin_t*);
        auto init_fn = (init_fn_t)zm_dlsym(handle, "zm_plugin_init");
        if (!init_fn) {
            zm_dlclose(handle);
            return fail(file + " is not a zm-next plugin: it has no zm_plugin_init (" + pcfg.path + ")");
        }
        PluginInstance inst;
        inst.handle = handle;
        std::memset(&inst.plugin, 0, sizeof(zm_plugin_t));
        init_fn(&inst.plugin);
        // The structs the host and the plugin exchange are only the same for the
        // same ABI version, so nothing more of this plugin is called.
        if (inst.plugin.version != ZM_PLUGIN_ABI_VERSION) {
            const uint32_t theirs = inst.plugin.version;
            zm_dlclose(handle);
            return fail(file + " was built for plugin ABI " + std::to_string(theirs) + ", this zm-next has " +
                        std::to_string(ZM_PLUGIN_ABI_VERSION) + " (" + pcfg.path + ")");
        }
        inst.config = pcfg;
        pipeline_.push_back(inst);
    }
    return true;
}

std::string PluginManager::nameOf(size_t i) const {
    return std::filesystem::path(pipeline_[i].config.path).stem().string();
}

bool PluginManager::feedsRecorder(size_t i) const {
    if (pipeline_[i].plugin.type == ZM_PLUGIN_STORE) return true;
    // The loader only makes trees (children come after their parent), so this ends.
    for (int c : pipeline_[i].config.children)
        if (c > static_cast<int>(i) && c < static_cast<int>(pipeline_.size()) && feedsRecorder(static_cast<size_t>(c)))
            return true;
    return false;
}

bool PluginManager::startAll(std::string* error) {
    failed_.clear();
    auto fail = [&](const std::string& why) {
        std::cerr << "[PluginManager] ERROR: " << why << std::endl;
        if (error) *error = why;
        return false;
    };
    if (pipeline_.empty()) return fail("the pipeline is empty");

    // Identify input plugin (first with type == ZM_PLUGIN_INPUT)
    size_t inputIdx = 0;
    for (; inputIdx < pipeline_.size(); ++inputIdx) {
        if (pipeline_[inputIdx].plugin.type == ZM_PLUGIN_INPUT)
            break;
    }
    if (inputIdx == pipeline_.size()) {
        return fail("the pipeline has no input plugin");
    }

    // One StageRunner (thread + bounded drop-queue) per non-input plugin,
    // index-aligned with pipeline_ (the input slot stays null).
    runners_.clear();
    runners_.resize(pipeline_.size());
    for (size_t i = 0; i < pipeline_.size(); ++i) {
        if (i == inputIdx) continue;
        const int depth = pipeline_[i].config.queue_depth > 0 ? pipeline_[i].config.queue_depth : 16;
        runners_[i] = std::make_unique<StageRunner>(&pipeline_[i].plugin, static_cast<size_t>(depth));
        runners_[i]->setName(nameOf(i));
        if (link_) runners_[i]->setRates(&link_->frameRates());
        if (offline_) {
            runners_[i]->setLossless();
            const auto told = [i](const Watch& w) {
                return w ? StageRunner::Told([&w, i](const zm_frame_hdr_t& hdr) { w(i, hdr); }) : StageRunner::Told();
            };
            runners_[i]->setWatch(told(seen_), told(checked_));
        }
    }
    // Resolve a node's downstream child runners from the tree topology.
    auto childRunnersOf = [&](size_t i) {
        std::vector<StageRunner*> kids;
        for (int ci : pipeline_[i].config.children)
            if (ci >= 0 && ci < static_cast<int>(pipeline_.size()) && runners_[ci])
                kids.push_back(runners_[ci].get());
        return kids;
    };
    for (size_t i = 0; i < pipeline_.size(); ++i)
        if (runners_[i]) runners_[i]->setChildren(childRunnersOf(i));

    // A stage that gives its output the stream id the socket carries (an
    // encoder's output_stream_id) feeds the socket itself: the capture never
    // sends that id, so live view shows the encoded picture, not the camera's.
    const int64_t carried = pipeline_[inputIdx].config.worker_stream;
    if (link_ && carried >= 0) {
        for (size_t i = 0; i < pipeline_.size(); ++i) {
            if (!runners_[i]) continue;
            const auto cfg = nlohmann::json::parse(pipeline_[i].config.config_json, nullptr, false);
            if (cfg.is_object() && cfg.contains("output_stream_id") && cfg["output_stream_id"].is_number_integer() &&
                cfg["output_stream_id"].get<int64_t>() == carried) {
                runners_[i]->setLink(link_, static_cast<uint32_t>(carried));
                std::cerr << "[PluginManager] socket carries stream " << carried << " from "
                          << pipeline_[i].config.path << std::endl;
            }
        }
    }

    // Start each non-input plugin with its StageRunner as host_ctx, so that
    // host->on_frame (chain_on_frame) routes its output into the children's
    // queues. Then start the stage threads.
    for (size_t i = 0; i < pipeline_.size(); ++i) {
        if (i == inputIdx) continue;
        auto& inst = pipeline_[i];
        inst.started = !inst.plugin.start ||
            inst.plugin.start(&inst.plugin, &gHost, runners_[i].get(), inst.config.config_json.c_str()) == 0;
        if (inst.started) continue;
        if (feedsRecorder(i)) return fail(nameOf(i) + " did not start (see the worker log)");
        std::cerr << "[PluginManager] WARN: " << nameOf(i) << " did not start; running without it" << std::endl;
        runners_[i]->disable();
        failed_.push_back(nameOf(i));
    }
    for (size_t i = 0; i < pipeline_.size(); ++i)
        if (runners_[i]) runners_[i]->start();

    for (size_t i = 0; i < pipeline_.size(); ++i)
        if (i != inputIdx && pipeline_[i].config.worker_stream >= 0)
            std::cerr << "[PluginManager] WARN: worker_stream is only read on the input node; ignored on "
                      << pipeline_[i].config.path << std::endl;
    if (link_) link_->setCaptureStream(pipeline_[inputIdx].config.worker_stream);

    // Capture thread: runs the input plugin and hands its frames to the input's children.
    captureThread_ = std::make_unique<CaptureThread>(&pipeline_[inputIdx].plugin,
                                                     childRunnersOf(inputIdx),
                                                     pipeline_[inputIdx].config.config_json, link_);
    if (!captureThread_->start()) return fail(nameOf(inputIdx) + " did not start (see the worker log)");
    return true;
}

void PluginManager::stopAll() {
    // Stop capture first: the capture thread stops the input plugin, whose
    // threads are joined, so no new frames reach the stages.
    if (captureThread_) {
        captureThread_->stop();
        captureThread_.reset();
    }
    if (offline_) {
        // The loader puts a parent before its children.
        for (size_t i = 0; i < runners_.size(); ++i) {
            if (!runners_[i]) continue;
            runners_[i]->finish();
            auto& inst = pipeline_[i];
            if (inst.started && inst.plugin.stop) inst.plugin.stop(&inst.plugin);
            inst.started = false;
        }
        runners_.clear();
        return;
    }
    // Stop the stage threads (join) so no plugin on_frame is in flight, then stop
    // the plugins. The input plugin was already stopped by the capture thread.
    for (auto& r : runners_)
        if (r) r->stop();
    for (auto& inst : pipeline_) {
        if (inst.plugin.type == ZM_PLUGIN_INPUT) continue;
        if (inst.started && inst.plugin.stop) {
            inst.plugin.stop(&inst.plugin);
        }
        inst.started = false;
    }
    runners_.clear();
}


size_t PluginManager::pluginCount() const {
    return pipeline_.size();
}


void* PluginManager::getHandle(size_t index) const {
    if (index < pipeline_.size())
        return pipeline_[index].handle;
    return nullptr;
}

} // namespace zm

