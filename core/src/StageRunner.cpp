#include "zm/StageRunner.hpp"
#include "zm/WorkerLink.hpp"
#include "zm_plugin.h"

#include <memory>

#include <iostream>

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
    if (!running_.exchange(false)) return;
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void StageRunner::deliver(const void* buf, size_t size) {
    if (!buf || size == 0) return;
    const auto* p = static_cast<const uint8_t*>(buf);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<uint8_t> item;
        if (queue_.size() >= max_depth_) {
            item = std::move(queue_.front());  // drop oldest; reuse its buffer
            queue_.pop_front();
            dropped_.fetch_add(1, std::memory_order_relaxed);
        } else if (!pool_.empty()) {
            item = std::move(pool_.back());
            pool_.pop_back();
        }
        item.assign(p, p + size);  // keeps capacity: no allocation once warm
        queue_.push_back(std::move(item));
    }
    cv_.notify_one();
}

void StageRunner::forwardToChildren(const void* buf, size_t size) {
    if (link_ && buf && size >= sizeof(zm_frame_hdr_t)) {
        const auto* hdr = static_cast<const zm_frame_hdr_t*>(buf);
        const bool keyframe = (hdr->flags & 1) != 0;
        if (hdr->hw_type == ZM_FRAME_COMPRESSED && hdr->stream_id == link_stream_ &&
            link_->carriesCaptureStream(hdr->stream_id) && link_->wantsMedia(keyframe)) {
            const auto* payload = static_cast<const uint8_t*>(buf) + sizeof(zm_frame_hdr_t);
            link_->sendMedia(1u /*video*/, keyframe, static_cast<int64_t>(hdr->pts_usec),
                             std::make_shared<std::vector<uint8_t>>(payload, payload + (size - sizeof(zm_frame_hdr_t))));
        }
    }
    for (auto* child : children_) {
        if (child) child->deliver(buf, size);
    }
}

void StageRunner::run() {
    while (running_.load()) {
        std::vector<uint8_t> item;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return !queue_.empty() || !running_.load(); });
            if (!running_.load()) break;  // drop any remaining backlog on shutdown
            item = std::move(queue_.front());
            queue_.pop_front();
        }
        if (plugin_ && plugin_->on_frame) {
            try {
                plugin_->on_frame(plugin_, item.data(), item.size());
            } catch (const std::exception& e) {
                std::cerr << "[StageRunner] plugin on_frame threw: " << e.what() << std::endl;
            } catch (...) {
                std::cerr << "[StageRunner] plugin on_frame threw (unknown)" << std::endl;
            }
        }
        processed_.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(mutex_);
        if (pool_.size() < kPoolMax) pool_.push_back(std::move(item));
    }
}

} // namespace zm
