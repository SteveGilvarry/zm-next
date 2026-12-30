#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "zm/FrameRates.hpp"
#include "zm_plugin.h"

namespace zm {

// Runs one pipeline stage (plugin) on its own thread with a bounded input queue.
// Decouples stages so a slow stage (e.g. a heavy detector) drops its own backlog
// instead of stalling capture, recording, or sibling branches.
//
// What a full queue drops depends on what is in it. Decoded frames stand alone, so
// the oldest goes. Compressed video is dropped up to a keyframe, never one packet:
// a hole spoils every picture after it until the next keyframe. It may also queue
// up to kVideoFloor packets (kVideoBytes) whatever the stage's depth, which is
// meant for decoded frames. Each kind has its own limit, so sound isn't lost to video.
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

    // Send this stage's compressed video and sound on `stream` to the worker socket as
    // well as to its children. For an encoder whose output is the stream the
    // socket carries (a privacy-masked live view). Call before start().
    void setLink(WorkerLink* link, uint32_t stream) { link_ = link; link_stream_ = stream; }

    // Where this stage's analysed pictures are counted. Call before start().
    void setRates(FrameRates* rates) { rates_ = rates; }
    // `seen` gets the header of every frame this stage takes from its queue, and
    // `checked` of those it says it has checked. Call before start().
    using Told = std::function<void(const zm_frame_hdr_t&)>;
    void setWatch(Told seen, Told checked) {
        seen_ = std::move(seen);
        checked_ = std::move(checked);
    }
    void countAnalysed() {
        if (rates_) rates_->analysed(this);
        if (checked_) checked_(current_);
    }

    // For work on a recording, where a missed frame is worse than a slow one: a
    // full queue makes the caller wait, and nothing is dropped. Call before start().
    void setLossless() { lossless_ = true; }

    void start();
    void stop();
    // Work off what is queued, then stop. Nothing may be delivered meanwhile.
    void finish();

    // For the log line when this stage falls behind. Call before start().
    void setName(std::string name) { name_ = std::move(name); }

    // From now on ignore every frame: this stage's plugin did not start.
    void disable() { disabled_.store(true); }

    // Enqueue a copy of the frame for this stage; drops queued frames if the
    // queue is full (see above). Thread-safe; never blocks the caller, unless
    // setLossless() was called.
    void deliver(const void* buf, size_t size);

    // Forward a produced frame to every downstream child (copies into their
    // queues). Called from the chain host->on_frame hook.
    void forwardToChildren(const void* buf, size_t size);

    uint64_t dropped() const { return dropped_.load(std::memory_order_relaxed); }
    uint64_t processed() const { return processed_.load(std::memory_order_relaxed); }

private:
    enum Kind { Other, Video, Audio, kKinds };
    struct Item {
        std::vector<uint8_t> data;
        Kind kind = Other;
        uint32_t stream = 0;
        bool keyframe = false;
    };

    void run();
    bool isFull(Kind kind, size_t incoming) const;
    void dropAt(size_t i);           // queue_[i]; its buffer goes back to the pool
    bool makeRoom(const Item& next, size_t size);  // false: drop `next` itself
    void warnBehind();

    zm_plugin_t* plugin_;
    size_t max_depth_;
    std::vector<StageRunner*> children_;
    WorkerLink* link_ = nullptr;
    uint32_t link_stream_ = 0;
    FrameRates* rates_ = nullptr;
    Told seen_, checked_;
    zm_frame_hdr_t current_{};      // the frame on_frame has; this stage's thread only
    bool lossless_ = false;
    bool finishing_ = false;        // leave once the queue is empty

    static constexpr size_t kVideoFloor = 64;
    static constexpr size_t kAudioFloor = 256;
    static constexpr size_t kVideoBytes = 16 * 1024 * 1024;

    std::string name_ = "stage";
    std::atomic<bool> disabled_{false};
    std::deque<Item> queue_;
    size_t queued_[kKinds] = {};              // items of each kind in queue_
    size_t videoBytes_ = 0;
    std::set<uint32_t> awaitKeyframe_;        // video streams dropping up to a keyframe
    std::chrono::steady_clock::time_point lastWarn_{};
    uint64_t warnedDropped_ = 0;
    std::vector<std::vector<uint8_t>> pool_;  // spare buffers, at most kPoolMax
    static constexpr size_t kPoolMax = 4;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable room_;            // lossless: the queue got shorter
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> processed_{0};
};

} // namespace zm
