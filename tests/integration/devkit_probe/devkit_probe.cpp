// Test fixture for the plugin dev kit (tests/integration/devkit_template.py).
// For every frame it publishes a detection of one person and one car, and it
// logs each example_tally event it sees, so the test can read the round trip
// from zm-core's output: this plugin -> host -> example_tally -> host -> here.
#include "zm_plugin.h"

#include <cstring>

namespace {
zm_host_api_t* g_host = nullptr;
void* g_ctx = nullptr;
void* g_sub = nullptr;

void on_event(void*, const char* text) {
    if (text && std::strstr(text, "\"type\":\"example_tally\"")) ZM_LOG_INFO("devkit_probe saw %s", text);
}

int start(zm_plugin_t*, zm_host_api_t* host, void* host_ctx, const char*) {
    zm_plugin_set_log_context(host, host_ctx);
    g_host = host;
    g_ctx = host_ctx;
    if (host->subscribe_evt) g_sub = host->subscribe_evt(host_ctx, on_event, nullptr);
    return 0;
}

void stop(zm_plugin_t*) {
    if (g_sub && g_host->unsubscribe_evt) g_host->unsubscribe_evt(g_ctx, g_sub);
    g_sub = nullptr;
}

void on_frame(zm_plugin_t*, const void* buf, size_t size) {
    if (g_host->publish_evt)
        g_host->publish_evt(g_ctx, "{\"type\":\"detection\",\"stream_id\":0,\"detections\":"
                                   "[{\"label\":\"person\"},{\"label\":\"car\"}]}");
    if (g_host->on_frame) g_host->on_frame(g_ctx, buf, size);
}
}  // namespace

extern "C" ZM_PLUGIN_EXPORT void zm_plugin_init(zm_plugin_t* plugin) {
    plugin->version = ZM_PLUGIN_ABI_VERSION;
    plugin->type = ZM_PLUGIN_PROCESS;
    plugin->instance = nullptr;
    plugin->start = start;
    plugin->stop = stop;
    plugin->on_frame = on_frame;
}
