// example_tally: the zm-next dev kit's starting point for a plugin.
//
// It listens for `detection` events, counts the boxes by label and publishes an
// `example_tally` event with the totals every `report_every` detections:
//
//   {"type":"example_tally","stream_id":0,"detections":10,"counts":{"car":3,"person":14}}
//
// Video passes through untouched. Between them these few functions use the whole
// plugin interface (zm_plugin.h): settings, logging, events in, events out, frames.
#include "zm_plugin.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>

using nlohmann::json;

namespace {

struct Tally {
    zm_host_api_t* host = nullptr;
    void* host_ctx = nullptr;
    void* subscription = nullptr;

    // Settings. Every key read here is a property in example_tally.schema.json;
    // the schema checker fails the build's check target when the two drift.
    int report_every = 10;
    bool count_frames = false;

    // Events arrive on other plugins' threads, frames on this stage's own.
    std::mutex mutex;
    std::map<std::string, uint64_t> counts;
    int detections = 0;
    std::atomic<uint64_t> frames{0};
    std::atomic<bool> running{false};
};

void on_event(void* user, const char* text) {
    auto* t = static_cast<Tally*>(user);
    if (!t->running.load() || !text) return;
    const json event = json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (!event.is_object() || event.value("type", "") != "detection") return;
    if (!event.contains("detections") || !event["detections"].is_array()) return;

    json report;
    {
        std::lock_guard<std::mutex> lock(t->mutex);
        for (const auto& box : event["detections"])
            if (box.is_object() && box.contains("label") && box["label"].is_string())
                ++t->counts[box["label"].get<std::string>()];
        if (++t->detections < t->report_every) return;
        report = {{"type", "example_tally"},
                  {"stream_id", event.value("stream_id", 0)},
                  {"detections", t->detections},
                  {"counts", t->counts}};
        if (t->count_frames) report["frames"] = t->frames.load();
        t->detections = 0;
        t->counts.clear();
    }
    // Publish through the host, outside the lock: other plugins run in this call.
    if (t->host->publish_evt) t->host->publish_evt(t->host_ctx, report.dump().c_str());
}

int start(zm_plugin_t* plugin, zm_host_api_t* host, void* host_ctx, const char* json_cfg) {
    zm_plugin_set_log_context(host, host_ctx);   // before any ZM_LOG_*
    auto* t = new Tally();
    t->host = host;
    t->host_ctx = host_ctx;

    // zm-core has already checked the settings against the schema when they
    // came from `configure`. A pipeline file given at start is not checked.
    const json cfg = json::parse(json_cfg ? json_cfg : "{}", nullptr, /*allow_exceptions=*/false);
    if (!cfg.is_object()) {
        ZM_LOG_ERROR("example_tally: the settings are not a JSON object");
        delete t;
        return -1;               // a non-zero start stops the pipeline from starting
    }
    if (cfg.contains("report_every") && cfg["report_every"].is_number_integer())
        t->report_every = cfg["report_every"].get<int>();
    if (cfg.contains("count_frames") && cfg["count_frames"].is_boolean())
        t->count_frames = cfg["count_frames"].get<bool>();
    if (t->report_every < 1) t->report_every = 1;

    t->running.store(true);
    plugin->instance = t;
    // Always subscribe through the host: a plugin is a library of its own and
    // does not share any zm-next object with the worker.
    if (host->subscribe_evt) t->subscription = host->subscribe_evt(host_ctx, on_event, t);
    ZM_LOG_INFO("example_tally: reporting every %d detections", t->report_every);
    return 0;
}

void stop(zm_plugin_t* plugin) {
    auto* t = static_cast<Tally*>(plugin ? plugin->instance : nullptr);
    if (!t) return;
    t->running.store(false);
    if (t->subscription && t->host->unsubscribe_evt) t->host->unsubscribe_evt(t->host_ctx, t->subscription);
    ZM_LOG_INFO("example_tally: stopped after %llu pictures", static_cast<unsigned long long>(t->frames.load()));
    plugin->instance = nullptr;
    // Left allocated on purpose: an event callback that started before the
    // unsubscribe may still be running, and it must not find freed memory.
}

// One buffer per call: a zm_frame_hdr_t, then the packet or picture it describes.
void on_frame(zm_plugin_t* plugin, const void* buf, size_t size) {
    auto* t = static_cast<Tally*>(plugin ? plugin->instance : nullptr);
    if (!t) return;
    t->frames.fetch_add(1, std::memory_order_relaxed);
    // Hand the frame to the stages below this one. A plugin that drops this
    // call ends the video there.
    if (t->host->on_frame) t->host->on_frame(t->host_ctx, buf, size);
}

}  // namespace

// The one symbol zm-core looks for.
extern "C" ZM_PLUGIN_EXPORT void zm_plugin_init(zm_plugin_t* plugin) {
    if (!plugin) return;
    plugin->version = ZM_PLUGIN_ABI_VERSION;   // zm-core refuses a plugin built for another
    plugin->type = ZM_PLUGIN_PROCESS;
    plugin->instance = nullptr;
    plugin->start = start;
    plugin->stop = stop;
    plugin->on_frame = on_frame;
}
