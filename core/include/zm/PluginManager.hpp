#pragma once


#include <functional>
#include <vector>
#include <string>
#include "zm_plugin.h"
#include "zm/CaptureThread.hpp"

#include <memory>

namespace zm {

class WorkerLink;   // optional media sink handed to the CaptureThread
class StageRunner;  // per-stage thread + bounded drop-queue

// Manages dynamic loading and lifecycle of C plugins for a pipeline
struct PluginConfig {
    std::string path;
    std::string config_json = "{}";   // for a node without a cfg
    // Indices (into the flattened pipeline vector) of this node's downstream
    // children, i.e. the plugins its output frames feed. Preserves the JSON tree
    // topology so the engine can route frames stage-to-stage instead of fanning
    // the captured frame flat to every plugin.
    std::vector<int> children;
    // Bounded input-queue depth for this stage's thread (drop-oldest when full).
    // Small for low-latency detectors; large for recorders that shouldn't drop.
    int queue_depth = 16;
    // Input node only: the capture stream_id the worker socket carries (see
    // WorkerLink::setCaptureStream). -1 = the first stream seen.
    int64_t worker_stream = -1;
};

class PluginManager {
public:
    PluginManager();
    ~PluginManager();

    // Load and dlopen a plugin at given path (legacy, for tests)
    bool loadPlugin(const std::string& path);

    // Load a pipeline: vector of PluginConfig (path, config, ...). False, with
    // `error` saying which library and why, when one can't be opened, has no
    // zm_plugin_init, or was built for another ZM_PLUGIN_ABI_VERSION. The
    // manager then holds no pipeline.
    bool loadPipeline(const std::vector<PluginConfig>& pipeline, std::string* error = nullptr);

    // Optional worker link that the CaptureThread taps compressed media into.
    // Must be set before startAll().
    void setWorkerLink(WorkerLink* link) { link_ = link; }

    // For a pipeline that works through a recording instead of a camera. Stages
    // wait for each other and drop nothing, and stopAll() works off every frame,
    // parents before children, so what a stage sends as it stops still arrives.
    // `seen` gets the pipeline index of a stage and the header of each frame it
    // takes, `checked` those it says it has checked (zm_frame_analysed). Both run
    // on the stage's thread. Call before startAll().
    using Watch = std::function<void(size_t stage, const zm_frame_hdr_t& frame)>;
    void setOffline(Watch seen = {}, Watch checked = {}) {
        offline_ = true;
        seen_ = std::move(seen);
        checked_ = std::move(checked);
    }

    // Start all plugins. False, with `error` naming the plugin, when recording
    // can't work: the input or a recorder (ZM_PLUGIN_STORE) didn't start, or a
    // stage between them. Call stopAll() then. Any other stage that didn't start
    // is left out, with everything downstream of it; see failedPlugins().
    bool startAll(std::string* error = nullptr);
    // Plugins left out by the last startAll(), by name.
    const std::vector<std::string>& failedPlugins() const { return failed_; }
    // Stop all plugins in the pipeline
    void stopAll();

    // Number of loaded plugins
    size_t pluginCount() const;

    // Get the raw handle for the plugin at index
    void* getHandle(size_t index) const;

private:
    struct PluginInstance {
        void* handle;
        zm_plugin_t plugin;
        PluginConfig config;
        bool started = false;
    };
    std::vector<void*> handles_; // legacy
    std::vector<PluginInstance> pipeline_;
    std::unique_ptr<class CaptureThread> captureThread_;
    WorkerLink* link_ = nullptr;  // not owned
    bool offline_ = false;
    Watch seen_, checked_;
    std::vector<std::string> failed_;
    std::string nameOf(size_t i) const;       // "store" for .../store/store.so
    bool feedsRecorder(size_t i) const;       // is a recorder, or has one downstream
    // One StageRunner (thread + bounded drop-queue) per non-input plugin. Used as
    // the host_ctx for each plugin so host->on_frame routes to that stage's
    // children's queues, decoupling stages so a slow one can't stall the rest.
    std::vector<std::unique_ptr<StageRunner>> runners_;
};

} // namespace zm
