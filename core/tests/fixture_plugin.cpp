// fixture_plugin.cpp - a plugin for test_plugin_manager, built once per type
// (FIXTURE_TYPE). {"start_result":-1} makes its start fail; an input sends
// {"frames":N} frames as it starts.
#include "zm_plugin.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <vector>

static std::atomic<int> g_frames{0};
static std::atomic<int> g_stops{0};

static int number(const char* json, const char* key) {
    const char* at = json ? std::strstr(json, key) : nullptr;
    return at ? std::atoi(at + std::strlen(key) + 2) : 0;   // skips `":`
}
static int start(zm_plugin_t*, zm_host_api_t* host, void* ctx, const char* cfg) {
    g_frames = 0;
    g_stops = 0;
    std::vector<unsigned char> f(sizeof(zm_frame_hdr_t) + 4);
    for (int i = number(cfg, "frames"); i > 0; --i) host->on_frame(ctx, f.data(), f.size());
    return number(cfg, "start_result");
}
static void stop(zm_plugin_t*) { ++g_stops; }
static void on_frame(zm_plugin_t*, const void*, size_t) { ++g_frames; }

extern "C" ZM_PLUGIN_EXPORT int fixture_frames() { return g_frames; }
extern "C" ZM_PLUGIN_EXPORT int fixture_stops() { return g_stops; }
extern "C" ZM_PLUGIN_EXPORT void zm_plugin_init(zm_plugin_t* p) {
    p->version = ZM_PLUGIN_ABI_VERSION;
    p->type = FIXTURE_TYPE;
    p->instance = nullptr;
    p->start = start;
    p->stop = stop;
    p->on_frame = on_frame;
}
