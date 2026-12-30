// What to ask of ONNX Runtime's OpenVINO execution provider.
#pragma once

#include <nlohmann/json.hpp>

#include <string>
#include <unordered_map>

namespace zm::detect {

// `threads` limits the processor device, 0 leaves the number to OpenVINO: every core it
// finds. The session's own thread count does not reach OpenVINO.
inline std::unordered_map<std::string, std::string> openvino_options(const std::string& device, int threads) {
    std::unordered_map<std::string, std::string> o{{"device_type", device}};
    // Not the provider's num_of_threads: that is deprecated, and also makes as many infer requests.
    // Pinning is off because each worker would tie its threads to the same few cores: four
    // cameras with two threads each shared one core and ran at a quarter of the speed.
    if (device == "CPU" && threads > 0)
        o["load_config"] = nlohmann::json{{"CPU", {{"INFERENCE_NUM_THREADS", std::to_string(threads)},
                                                   {"ENABLE_CPU_PINNING", false}}}}.dump();
    return o;
}

}  // namespace zm::detect
