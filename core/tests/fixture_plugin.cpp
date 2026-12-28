// fixture_plugin.cpp - a plugin for test_plugin_manager, built once per type
// (FIXTURE_TYPE). {"start_result":-1} makes its start fail; an input sends
// {"frames":N} compressed frames as it starts. Every other type counts each
// frame as analysed.
#include "zm_plugin.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <vector>

static std::atomic<int> g_frames{0};
static std::atomic<int> g_stops{0};
static zm_host_api_t* g_host = nullptr;
static void* g_ctx = nullptr;

static int number(const char* json, const char* key) {
    const char* at = json ? std::strstr(json, key) : nullptr;
    return at ? std::atoi(at + std::strlen(key) + 2) : 0;   // skips `":`
}
static int start(zm_plugin_t*, zm_host_api_t* host, void* ctx, const char* cfg) {
    g_frames = 0;
    g_stops = 0;
    g_host = host;
    g_ctx = ctx;
    std::vector<unsigned char> f(sizeof(zm_frame_hdr_t) + 4);
    zm_frame_hdr_t hdr{};
    hdr.hw_type = ZM_FRAME_COMPRESSED;
    hdr.flags = 1;
    std::memcpy(f.data(), &hdr, sizeof(hdr));
    for (int i = number(cfg, "frames"); i > 0; --i) host->on_frame(ctx, f.data(), f.size());
    return number(cfg, "start_result");
}
static void stop(zm_plugin_t*) { ++g_stops; }
static void on_frame(zm_plugin_t*, const void*, size_t) {
    ++g_frames;
    zm_frame_analysed(g_host, g_ctx);
}

#ifndef FIXTURE_ABI
#define FIXTURE_ABI ZM_PLUGIN_ABI_VERSION
#endif

extern "C" ZM_PLUGIN_EXPORT int fixture_frames() { return g_frames; }
extern "C" ZM_PLUGIN_EXPORT int fixture_stops() { return g_stops; }
extern "C" ZM_PLUGIN_EXPORT void zm_plugin_init(zm_plugin_t* p) {
    p->version = FIXTURE_ABI;
    p->type = FIXTURE_TYPE;
    p->instance = nullptr;
    p->start = start;
    p->stop = stop;
    p->on_frame = on_frame;
}
