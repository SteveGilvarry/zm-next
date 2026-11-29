#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "zm_plugin.h"

namespace zm {

class WorkerLink;   // optional media sink (per-monitor worker socket)
class StageRunner;  // downstream stage threads (input plugin's children)

// Runs the pipeline's input plugin. Each captured frame is handed straight from
// the plugin's callback to the worker link (compressed media) and to the input
// plugin's downstream stage runners; nothing is buffered here. Stage runners own
// their queues, so a slow stage drops its own backlog without blocking capture.
class CaptureThread {
public:
    CaptureThread(zm_plugin_t* inputPlugin,
                  const std::vector<StageRunner*>& outputs,
                  const std::string& inputConfig,
                  WorkerLink* link = nullptr);
    ~CaptureThread();

    // Start the input plugin (on this object's thread, in case its start blocks).
    void start();
    // Stop the input plugin and join. No frames are delivered after this returns.
    void stop();

    // host->on_frame for the input plugin; may be called from several plugin
    // threads at once (one per stream).
    void onFrame(const void* buf, size_t size);

private:
    void run();

    zm_plugin_t* inputPlugin_;
    std::vector<StageRunner*> outputs_;
    std::string inputConfig_;
    WorkerLink* link_;

    std::thread thread_;
    std::atomic<bool> running_{false};
    std::mutex mutex_;
    std::condition_variable cv_;
};

} // namespace zm
