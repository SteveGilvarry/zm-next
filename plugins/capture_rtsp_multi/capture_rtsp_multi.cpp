#include "zm_plugin.h"
#include "stream_manager.hpp"
#include "url_credentials.hpp"

#include <memory>
#include <cstring>

extern "C" {
#include <libavutil/log.h>
#include <libavutil/macros.h>
#include <libavutil/version.h>
}
#ifdef _WIN32
#include <windows.h>
#endif

// FFmpeg's own default log callback, as a pointer that stays valid after this
// plugin is unloaded. On Windows the FFmpeg headers don't mark functions
// dllimport, so `av_log_default_callback` written here is the address of this
// DLL's import stub, which disappears with us; ask avutil's DLL for the real one.
using av_log_cb = void (*)(void*, int, const char*, va_list);
static av_log_cb ffmpeg_default_log_callback() {
#ifdef _WIN32
    const char* dll = "avutil-" AV_STRINGIFY(LIBAVUTIL_VERSION_MAJOR) ".dll";
    if (HMODULE avutil = GetModuleHandleA(dll)) {
        if (FARPROC p = GetProcAddress(avutil, "av_log_default_callback"))
            return reinterpret_cast<av_log_cb>(p);
    }
    return nullptr;  // av_log then drops messages instead of jumping into freed code
#else
    return av_log_default_callback;
#endif
}

// Global pointers for FFmpeg to ZoneMinder log callback
static zm_host_api_t* g_host_api = nullptr;
static void* g_host_ctx = nullptr;

// FFmpeg log callback that routes through ZoneMinder logging
static void ffmpeg_log_callback(void* avcl, int level, const char* fmt, va_list args) {
    // Only forward FFmpeg logs at INFO or higher; check before formatting.
    if (level > AV_LOG_INFO) return;
    char buf[1024];
    vsnprintf(buf, sizeof(buf), fmt, args);
    
    zm_log_level_t zm_level;
    if (level <= AV_LOG_ERROR) zm_level = ZM_LOG_ERROR;
    else if (level <= AV_LOG_WARNING) zm_level = ZM_LOG_WARN;
    else zm_level = ZM_LOG_INFO;
    
    if (g_host_api && g_host_api->log) {
        // FFmpeg may quote the (credentialed) URL it is opening.
        g_host_api->log(g_host_ctx, zm_level, zm::capture::redact_text(buf).c_str());
    }
}

// Plugin context structure
struct RtspMultiContext {
    std::unique_ptr<StreamManager> stream_manager;
    zm_host_api_t* host_api;
    void* host_ctx;
    
    RtspMultiContext() : stream_manager(nullptr), host_api(nullptr), host_ctx(nullptr) {}
    
    void log(zm_log_level_t level, const char* msg) {
        if (host_api && host_api->log) {
            host_api->log(host_ctx, level, msg);
        }
    }
};

// Plugin implementation functions
static int rtsp_multi_start(zm_plugin_t* plugin, zm_host_api_t* host, void* host_ctx, const char* json_cfg) {
    if (!plugin || !host || !json_cfg) {
        return -1;
    }
    
    // Store global references for FFmpeg logging
    g_host_api = host;
    g_host_ctx = host_ctx;
    
    // Setup FFmpeg logging
    av_log_set_callback(ffmpeg_log_callback);
    av_log_set_level(AV_LOG_INFO);
    
    // Create plugin context
    auto* ctx = new RtspMultiContext();
    ctx->host_api = host;
    ctx->host_ctx = host_ctx;
    plugin->instance = ctx;
    
    ctx->log(ZM_LOG_INFO, "Starting multi-stream RTSP capture plugin");
    
    // Create and initialize stream manager
    ctx->stream_manager = std::make_unique<StreamManager>();
    if (!ctx->stream_manager->initialize(host, host_ctx, json_cfg)) {
        ctx->log(ZM_LOG_ERROR, "Failed to initialize stream manager");
        delete ctx;
        plugin->instance = nullptr;
        return -1;
    }
    
    // Start all configured streams
    if (!ctx->stream_manager->start_all_streams()) {
        ctx->log(ZM_LOG_ERROR, "Failed to start all streams");
        delete ctx;
        plugin->instance = nullptr;
        return -1;
    }
    
    ctx->log(ZM_LOG_INFO, "Multi-stream RTSP capture plugin started successfully");
    return 0;
}

static void rtsp_multi_stop(zm_plugin_t* plugin) {
    if (!plugin || !plugin->instance) {
        return;
    }
    
    auto* ctx = static_cast<RtspMultiContext*>(plugin->instance);
    ctx->log(ZM_LOG_INFO, "Stopping multi-stream RTSP capture plugin");
    
    // Stop all streams
    if (ctx->stream_manager) {
        ctx->stream_manager->stop_all_streams();
        ctx->stream_manager.reset();
    }
    
    ctx->log(ZM_LOG_INFO, "Multi-stream RTSP capture plugin stopped");

    // The callback is process-wide and points into this library. Hand logging
    // back to FFmpeg before the host unloads us, or the next av_log() from any
    // other plugin jumps into unmapped code.
    av_log_set_callback(ffmpeg_default_log_callback());

    delete ctx;
    plugin->instance = nullptr;
    
    // Clear global references
    g_host_api = nullptr;
    g_host_ctx = nullptr;
}

static void rtsp_multi_on_frame(zm_plugin_t* plugin, const void* buf, size_t size) {
    // This is an input plugin, so it doesn't receive frames from upstream
    // Instead, it generates frames and sends them via the host API
    (void)plugin;
    (void)buf;
    (void)size;
}

// Plugin initialization
extern "C" {

ZM_PLUGIN_EXPORT
void zm_plugin_init(zm_plugin_t* plugin) {
    if (!plugin) {
        return;
    }
    
    // Initialize plugin structure
    std::memset(plugin, 0, sizeof(zm_plugin_t));
    
    plugin->version = 1;
    plugin->type = ZM_PLUGIN_INPUT;
    plugin->start = rtsp_multi_start;
    plugin->stop = rtsp_multi_stop;
    plugin->on_frame = rtsp_multi_on_frame;
    plugin->instance = nullptr;
}

// Compatibility alias
ZM_PLUGIN_EXPORT
void init_plugin(zm_plugin_t* plugin) {
    zm_plugin_init(plugin);
}

} // extern "C"
