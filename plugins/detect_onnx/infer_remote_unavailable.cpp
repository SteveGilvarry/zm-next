// RemoteInferClient for platforms without the zm-infer daemon (Windows). zm-infer
// is CUDA on Linux and its socket code is POSIX, so here the client reports the
// daemon as down once and drops every request. detect_onnx then behaves as it
// does on Linux when infer_endpoint points at a daemon that is not running.
#include "infer_remote.hpp"

namespace zm::infer {

RemoteInferClient::RemoteInferClient(Config cfg) : cfg_(std::move(cfg)) {}
RemoteInferClient::~RemoteInferClient() = default;

std::optional<std::vector<Box>> RemoteInferClient::infer(const float*, const Letterbox&, float,
                                                         const std::vector<int>&) {
    if (!reported_down_) {
        reported_down_ = true;
        if (cfg_.on_state) cfg_.on_state(false, "zm-infer is not available on this platform");
    }
    ++dropped_;
    return std::nullopt;
}

}  // namespace zm::infer
