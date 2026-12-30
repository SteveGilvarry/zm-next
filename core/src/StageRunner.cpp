#include "zm/StageRunner.hpp"
#include "zm/WorkerLink.hpp"
#include "zm_plugin.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <memory>

namespace zm {

StageRunner::StageRunner(zm_plugin_t* plugin, size_t max_depth)
    : plugin_(plugin), max_depth_(max_depth ? max_depth : 1) {}

StageRunner::~StageRunner() {
    stop();
}

void StageRunner::start() {
    if (running_.exchange(true)) return;
    thread_ = std::thread(&StageRunner::run, this);
}

void StageRunner::stop() {
    {
        // Under the lock: the thread checks running_ and goes to sleep while holding
        // it, so a stop between those two steps would otherwise wake nobody.
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_.exchange(false)) return;
    }
    cv_.notify_all();
    room_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void StageRunner::finish() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_.load()) return;
        finishing_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    running_.store(false);
}

void StageRunner::deliver(const void* buf, size_t size) {
    if (!buf || size == 0 || disabled_.load(std::memory_order_relaxed)) return;
    const auto* p = static_cast<const uint8_t*>(buf);
    Item item;
    if (size >= sizeof(zm_frame_hdr_t) && *p != '{') {   // '{': a JSON message, not a frame
        zm_frame_hdr_t hdr;
        std::memcpy(&hdr, p, sizeof(hdr));
        item.kind = hdr.hw_type == ZM_FRAME_COMPRESSED ? Video
                  : hdr.hw_type == ZM_FRAME_COMPRESSED_AUDIO ? Audio : Other;
        item.stream = hdr.stream_id;
        item.keyframe = (hdr.flags & 1u) != 0;
    }
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (lossless_) {
            room_.wait(lock, [&] { return !isFull(item.kind, size) || !running_.load(); });
            if (!running_.load()) return;
        } else if (!makeRoom(item, size)) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            warnBehind();
            return;
        }
        if (!pool_.empty()) {
            item.data = std::move(pool_.back());
            pool_.pop_back();
        }
        item.data.assign(p, p + size);  // keeps capacity: no allocation once warm
        ++queued_[item.kind];
        if (item.kind == Video) videoBytes_ += size;
        queue_.push_back(std::move(item));
        warnBehind();
    }
    cv_.notify_one();
}

bool StageRunner::isFull(Kind kind, size_t incoming) const {
    switch (kind) {
        case Video:
            return queued_[Video] >= max_depth_ &&
                   (queued_[Video] >= kVideoFloor || videoBytes_ + incoming > kVideoBytes);
        case Audio: return queued_[Audio] >= std::max(max_depth_, kAudioFloor);
        default:    return queued_[Other] >= max_depth_;
    }
}

void StageRunner::dropAt(size_t i) {
    Item& it = queue_[i];
    --queued_[it.kind];
    if (it.kind == Video) videoBytes_ -= it.data.size();
    if (pool_.size() < kPoolMax) pool_.push_back(std::move(it.data));
    queue_.erase(queue_.begin() + static_cast<std::ptrdiff_t>(i));
    dropped_.fetch_add(1, std::memory_order_relaxed);
}

// Caller holds mutex_.
bool StageRunner::makeRoom(const Item& next, size_t size) {
    if (next.kind == Video && awaitKeyframe_.count(next.stream)) {
        if (!next.keyframe) return false;
        awaitKeyframe_.erase(next.stream);
    }
    if (!isFull(next.kind, size)) return true;

    if (next.kind != Video) {
        for (size_t i = 0; i < queue_.size(); ++i)
            if (queue_[i].kind == next.kind) { dropAt(i); break; }
        return true;
    }

    // Give up this stream's oldest pictures: everything before its second keyframe
    // in the queue, or all of it when `next` is the next keyframe.
    const auto mine = [&](const Item& it) { return it.kind == Video && it.stream == next.stream; };
    size_t keep = queue_.size();
    bool started = false;
    for (size_t i = 0; i < queue_.size(); ++i) {
        if (!mine(queue_[i])) continue;
        if (started && queue_[i].keyframe) { keep = i; break; }
        started = true;
    }
    if (keep == queue_.size() && !next.keyframe) {
        // One unfinished group: keep it, it still decodes, and leave out the rest.
        awaitKeyframe_.insert(next.stream);
        return false;
    }
    for (size_t i = keep; i-- > 0;)
        if (mine(queue_[i])) dropAt(i);
    if (!isFull(Video, size) || next.keyframe) return true;
    awaitKeyframe_.insert(next.stream);
    return false;
}

// Caller holds mutex_. At most one line every ten seconds.
void StageRunner::warnBehind() {
    const uint64_t total = dropped_.load(std::memory_order_relaxed);
    if (total == warnedDropped_) return;
    const auto now = std::chrono::steady_clock::now();
    if (lastWarn_.time_since_epoch().count() != 0 && now - lastWarn_ < std::chrono::seconds(10)) return;
    std::cerr << "[StageRunner] WARN: " << name_ << " is behind; dropped "
              << total - warnedDropped_ << " frames" << std::endl;
    lastWarn_ = now;
    warnedDropped_ = total;
}

void StageRunner::forwardToChildren(const void* buf, size_t size) {
    if (link_ && buf && size >= sizeof(zm_frame_hdr_t)) {
        const auto* hdr = static_cast<const zm_frame_hdr_t*>(buf);
        const bool isAudio = hdr->hw_type == ZM_FRAME_COMPRESSED_AUDIO;
        const bool keyframe = !isAudio && (hdr->flags & 1) != 0;
        if ((isAudio || hdr->hw_type == ZM_FRAME_COMPRESSED) && hdr->stream_id == link_stream_ &&
            link_->carriesCaptureStream(hdr->stream_id) && link_->wantsMedia(keyframe)) {
            const auto* payload = static_cast<const uint8_t*>(buf) + sizeof(zm_frame_hdr_t);
            link_->sendMedia(isAudio ? 2u : 1u, keyframe, static_cast<int64_t>(hdr->pts_usec),
                             std::make_shared<std::vector<uint8_t>>(payload, payload + (size - sizeof(zm_frame_hdr_t))));
        }
    }
    for (auto* child : children_) {
        if (child) child->deliver(buf, size);
    }
}

void StageRunner::run() {
    while (running_.load()) {
        Item item;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return !queue_.empty() || finishing_ || !running_.load(); });
            if (!running_.load()) break;  // drop any remaining backlog on shutdown
            if (queue_.empty()) break;    // finish(): all worked off
            item = std::move(queue_.front());
            queue_.pop_front();
            --queued_[item.kind];
            if (item.kind == Video) videoBytes_ -= item.data.size();
        }
        if (lossless_) room_.notify_all();
        if (item.data.size() >= sizeof(current_)) std::memcpy(&current_, item.data.data(), sizeof(current_));
        if (seen_) seen_(current_);
        if (plugin_ && plugin_->on_frame) {
            try {
                plugin_->on_frame(plugin_, item.data.data(), item.data.size());
            } catch (const std::exception& e) {
                std::cerr << "[StageRunner] plugin on_frame threw: " << e.what() << std::endl;
            } catch (...) {
                std::cerr << "[StageRunner] plugin on_frame threw (unknown)" << std::endl;
            }
        }
        processed_.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(mutex_);
        if (pool_.size() < kPoolMax) pool_.push_back(std::move(item.data));
    }
}

} // namespace zm
