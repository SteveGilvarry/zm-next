#pragma once
// Cross-platform dynamic-loader shim: POSIX dlopen/dlsym/dlclose/dlerror vs the
// Win32 LoadLibrary/GetProcAddress/FreeLibrary family. Handles are void* on both
// (HMODULE is a pointer). ZM_PLUGIN_EXT is the platform plugin file extension.

#include <string>

#if defined(_WIN32)
#define ZM_PLUGIN_EXT ".dll"
#elif defined(__APPLE__)
#define ZM_PLUGIN_EXT ".dylib"
#else
#define ZM_PLUGIN_EXT ".so"
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <filesystem>
// A plugin's DLL dependencies resolve from its own folder first (FFmpeg,
// onnxruntime, ... deployed beside it), then the exe's folder (the app-local
// VC++ runtime an install ships, e.g. msvcp140_1.dll that onnxruntime.dll needs
// and zm-core.exe doesn't import), then System32. LOAD_WITH_ALTERED_SEARCH_PATH
// skips the exe's folder, so it only works where the VC++ runtime is installed
// system-wide; it stays as the fallback for build trees that rely on PATH.
inline void* zm_dlopen(const char* path) {
    std::error_code ec;
    std::filesystem::path p = std::filesystem::absolute(path, ec);
    if (ec) p = path;
    HMODULE h = ::LoadLibraryExW(p.c_str(), nullptr,
                                 LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!h && ::GetLastError() == ERROR_MOD_NOT_FOUND)
        h = ::LoadLibraryExW(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    return reinterpret_cast<void*>(h);
}
inline void* zm_dlsym(void* h, const char* sym) {
    return reinterpret_cast<void*>(::GetProcAddress(reinterpret_cast<HMODULE>(h), sym));
}
inline void zm_dlclose(void* h) { ::FreeLibrary(reinterpret_cast<HMODULE>(h)); }
inline std::string zm_dlerror() {
    DWORD e = ::GetLastError();
    if (!e) return "(no error)";
    char* msg = nullptr;
    ::FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                         FORMAT_MESSAGE_IGNORE_INSERTS,
                     nullptr, e, 0, reinterpret_cast<char*>(&msg), 0, nullptr);
    std::string s = msg ? msg : "(unknown error)";
    if (msg) ::LocalFree(msg);
    return s;
}
#else
#include <dlfcn.h>
inline void* zm_dlopen(const char* path) { return ::dlopen(path, RTLD_NOW); }
inline void* zm_dlsym(void* h, const char* sym) { return ::dlsym(h, sym); }
inline void zm_dlclose(void* h) { ::dlclose(h); }
inline std::string zm_dlerror() { const char* e = ::dlerror(); return e ? e : "(no error)"; }
#endif
