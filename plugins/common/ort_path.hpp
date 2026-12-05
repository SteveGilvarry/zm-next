#pragma once
// Ort::Session takes the model path as const ORTCHAR_T*: char on POSIX, wchar_t
// on Windows. ort_path(p).c_str() fits either. Paths are widened byte by byte,
// so on Windows they must be ASCII (as every configured path is today).
#include <onnxruntime_cxx_api.h>
#include <string>

namespace zm {
inline std::basic_string<ORTCHAR_T> ort_path(const std::string& p) {
    return std::basic_string<ORTCHAR_T>(p.begin(), p.end());
}
}  // namespace zm
