#include "zm/CaptureThread.hpp"
#include "zm/WorkerLink.hpp"
#include "zm/StageRunner.hpp"
#include <memory>

// The core host API (PluginManager.cpp): logging and events go through the
// secret redactor, and event subscription reaches the host's EventBus.
extern zm_host_api_t gHost;

namespace zm {

namespace {
void input_on_frame(void* host_ctx, const void* buf, size_t size) {
    if (host_ctx) static_cast<CaptureThread*>(host_ctx)->onFrame(buf, size);
}
}  // namespace

CaptureThread::CaptureThread(zm_plugin_t* inputPlugin,
                             const std::vector<StageRunner*>& outputs,
                             const std::string& inputConfig,
                             WorkerLink* link)
    : inputPlugin_(inputPlugin), outputs_(outputs), inputConfig_(inputConfig), link_(link) {}

CaptureThread::~CaptureThread() {
    stop();
}

bool CaptureThread::start() {
    if (running_.exchange(true)) return true;
    started_ = {};
    auto started = started_.get_future();
    thread_ = std::thread(&CaptureThread::run, this);
    return started.wait_for(kStartWait) != std::future_status::ready || started.get();
}

void CaptureThread::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);  // so run() can't miss the wake-up
        if (!running_.exchange(false)) return;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void CaptureThread::onFrame(const void* buf, size_t size) {
    if (!buf || size < sizeof(zm_frame_hdr_t)) return;
    const auto* hdr = static_cast<const zm_frame_hdr_t*>(buf);

    // Compressed access units go to the worker link as one refcounted copy shared
    // by every consumer queue. With no client connected only video keyframes are
    // copied, to keep the cached keyframe a late joiner starts from. Only one
    // capture stream feeds the link (WorkerLink::setCaptureStream); the input's
    // children get every stream.
    if (link_) {
        const bool isVideo = (hdr->hw_type == ZM_FRAME_COMPRESSED);
        const bool isAudio = (hdr->hw_type == ZM_FRAME_COMPRESSED_AUDIO);
        const bool keyframe = (hdr->flags & 1) != 0;
        if (isVideo) link_->frameRates().captured(hdr->stream_id);
        if ((isVideo || isAudio) && link_->carriesCaptureStream(hdr->stream_id) &&
            link_->wantsMedia(isVideo && keyframe)) {
            const auto* payload = static_cast<const uint8_t*>(buf) + sizeof(zm_frame_hdr_t);
            auto shared = std::make_shared<std::vector<uint8_t>>(payload, payload + (size - sizeof(zm_frame_hdr_t)));
            // WorkerLink StreamKind: 1 = VIDEO, 2 = AUDIO.
            link_->sendMedia(isVideo ? 1u : 2u, keyframe, static_cast<int64_t>(hdr->pts_usec), std::move(shared));
        }
    }

    for (auto* out : outputs_) {
        if (out) out->deliver(buf, size);
    }
}

void CaptureThread::run() {
    zm_host_api_t host = gHost;
    host.on_frame = input_on_frame;
    host.frame_analysed = nullptr;   // host_ctx is this, not a StageRunner
    const bool ok = !inputPlugin_->start ||
                    inputPlugin_->start(inputPlugin_, &host, this, inputConfig_.c_str()) == 0;
    started_.set_value(ok);
    if (!ok) return;

    {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] { return !running_.load(); });
    }

    // Stopping the plugin joins its capture threads, so no onFrame runs after this.
    if (inputPlugin_->stop)
        inputPlugin_->stop(inputPlugin_);
}

} // namespace zm
