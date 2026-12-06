#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "zm_plugin.h"

namespace zm {

// Runs one pipeline stage (plugin) on its own thread with a bounded, drop-oldest
// input queue. Decouples stages so a slow stage (e.g. a heavy detector) drops its
// own backlog instead of stalling capture, recording, or sibling branches.
//
// Frames are delivered as owned copies of the [zm_frame_hdr_t][payload] buffer.
// Copies land in recycled buffers (a small pool per runner), so steady-state
// delivery doesn't allocate.
// A plugin's on_frame runs on this runner's thread; when it forwards downstream
// via host->on_frame, the host routes that to forwardToChildren(), which copies
// into each child runner's queue.
class WorkerLink;

class StageRunner {
public:
    StageRunner(zm_plugin_t* plugin, size_t max_depth);
    ~StageRunner();

    StageRunner(const StageRunner&) = delete;
    StageRunner& operator=(const StageRunner&) = delete;

    void setChildren(std::vector<StageRunner*> children) { children_ = std::move(children); }

    // Send this stage's compressed video on `stream` to the worker socket as
    // well as to its children. For an encoder whose output is the stream the
    // socket carries (a privacy-masked live view). Call before start().
    void setLink(WorkerLink* link, uint32_t stream) { link_ = link; link_stream_ = stream; }

    void start();
    void stop();

    // Enqueue a copy of the frame for this stage; drops the oldest queued frame
    // if the queue is full. Thread-safe; never blocks the caller.
    void deliver(const void* buf, size_t size);

    // Forward a produced frame to every downstream child (copies into their
    // queues). Called from the chain host->on_frame hook.
    void forwardToChildren(const void* buf, size_t size);

    uint64_t dropped() const { return dropped_.load(std::memory_order_relaxed); }
    uint64_t processed() const { return processed_.load(std::memory_order_relaxed); }

private:
    void run();

    zm_plugin_t* plugin_;
    size_t max_depth_;
    std::vector<StageRunner*> children_;
    WorkerLink* link_ = nullptr;
    uint32_t link_stream_ = 0;

    std::deque<std::vector<uint8_t>> queue_;
    std::vector<std::vector<uint8_t>> pool_;  // spare buffers, at most kPoolMax
    static constexpr size_t kPoolMax = 4;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> processed_{0};
};

} // namespace zm
