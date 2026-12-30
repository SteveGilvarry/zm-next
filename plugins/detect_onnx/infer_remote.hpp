#pragma once
// Shared inference over a Unix socket: the per-GPU `zm-infer` daemon holds the
// only CUDA context + ONNX Runtime session on its GPU, and every zm-core worker
// sends it preprocessed tensors instead of loading a session of its own
// (zm-api docs/ZMNEXT_SHARED_INFERENCE_PLAN.md).
//
// This file is the protocol, the server and the client. It has no CUDA or ONNX
// Runtime in it: the server runs inference through two callbacks, so the daemon
// (src/zm-infer.cpp) plugs the real engine in and tests plug in a fake.
//
// Wire: the stream-socket 24-byte header (zm/stream_socket_protocol.hpp) with
// message types local to this socket. Integers and floats are little-endian,
// as everywhere else on that wire; both ends run on the same machine.
//
//   daemon -> client  InferHello   JSON {protocol, version, gpu, control_peer}
//   client -> daemon  Register     JSON {model_path, net, format?}
//   daemon -> client  RegisterAck  JSON {ok, model_id | error}
//   client -> daemon  Submit       SubmitHead + i32 allow[n_allow] + f32 chw[3*net*net]
//   daemon -> client  Result       ResultHead + WireBox[n]  (or an error string)
//   client -> daemon  Ping         (empty)
//   daemon -> client  Pong         JSON {clients, models, requests, errors}
//
// The tensor is always RGB in 0..1; the daemon turns it into what the model wants.
//
// header.sequence carries the request number; a Result echoes its Submit's.
//
// Only peers whose uid is allowed (the daemon's own euid, plus --allow-uid) may
// register or submit. Others get a hello with control_peer:false and are closed;
// so does any peer past max_clients, with an "error" saying why.
//
// Failure policy (client): never block the video path. A request has a deadline;
// when the daemon is down or late the client drops that detection, reports
// "down" once, and retries the connection with backoff (1 s doubling to 30 s).
// It never falls back to a local session: N workers allocating GPU sessions at
// once is the failure this design exists to avoid.

#include "detect_postprocess.hpp"  // Box, Letterbox, ModelRef

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace zm::infer {

using zm::detect::Box;
using zm::detect::Letterbox;
using zm::detect::ModelRef;

constexpr uint32_t kProtocol = 1;
constexpr int kMaxNet = 1664;  // 3*net*net floats must fit the 32 MB frame cap

enum class Msg : uint8_t {
    InferHello = 0x20, Register = 0x21, RegisterAck = 0x22,
    Submit = 0x23, Result = 0x24, Ping = 0x25, Pong = 0x26,
};

#pragma pack(push, 1)
struct SubmitHead {
    uint32_t model_id;
    float conf;
    int32_t net, src_w, src_h;
    float scale;
    int32_t pad_x, pad_y;
    uint32_t n_allow;
};
struct ResultHead {
    uint32_t status;  // 0 ok, 1 error (UTF-8 message follows instead of boxes)
    uint32_t count;
};
struct WireBox {
    float x, y, w, h, confidence;
    int32_t class_id;
};
#pragma pack(pop)

// ---------------------------------------------------------------------------
// Server
// ---------------------------------------------------------------------------
class InferServer {
public:
    // Load (or find) a model; return false and set `error` on failure.
    using LoadFn = std::function<bool(const ModelRef& model, std::string& error)>;
    // Run one tensor (host memory, 3*model.net*model.net floats, valid for the call: it points
    // into the session's receive buffer). May throw; the request then gets an
    // error Result and `on_infer_error` is called with the message.
    using InferFn = std::function<std::vector<Box>(const ModelRef& model, const float* chw, const Letterbox& lb,
                                                   float conf, const std::vector<int>& allow)>;
    struct Config {
        std::string socket_path;
        std::vector<uint32_t> allowed_uids;  // empty = this process's euid only
        std::string version;                 // reported in the hello
        int gpu = 0;
        std::function<void(const std::string&)> on_infer_error;  // e.g. exit on a sticky CUDA error
        // The daemon is the detection single point of failure for every camera on
        // its GPU, so nothing a peer does may pin it:
        uint32_t max_clients = 64;      // allowed peers at once; more get a refusing hello
        int register_timeout_ms = 5000; // a peer that hasn't registered by then is dropped
        size_t max_models = 8;          // distinct ModelRefs, each a session on the GPU
        // Optional allocator for each session's receive buffer, which submits are
        // read straight into and handed to InferFn from. zm-infer gives pinned
        // memory, so the engine's copy to the GPU is DMA. Unset, or returning
        // null, means ordinary memory.
        std::function<void*(size_t)> host_alloc;
        std::function<void(void*)> host_free;
    };

    InferServer(Config cfg, LoadFn load, InferFn infer);
    ~InferServer();
    InferServer(const InferServer&) = delete;
    InferServer& operator=(const InferServer&) = delete;

    bool start(std::string& error);
    void stop();

    uint64_t requests() const { return requests_.load(); }
    uint64_t errors() const { return errors_.load(); }
    int clients() const { return clients_.load(); }
    // Engine calls running now, and engine calls that have returned (with boxes
    // or an error). Work in flight with no completion for long is a wedged GPU,
    // which no request timeout can see from inside the daemon (zm-infer's watchdog).
    uint32_t inflight() const { return inflight_.load(); }
    uint64_t completed() const { return completed_.load(); }

private:
    void acceptLoop();
    void serve(int fd);
    void serveSession(int fd);  // an admitted peer: register, submit, ping

    Config cfg_;
    LoadFn load_;
    InferFn infer_;
    int listen_fd_ = -1;
    int lock_fd_ = -1;  // flock on <socket>.lock: one daemon per socket
    std::atomic<bool> running_{false};
    std::thread accept_thread_;
    std::mutex threads_mu_;
    std::vector<std::thread> client_threads_;
    std::vector<int> client_fds_;
    std::atomic<uint64_t> requests_{0}, errors_{0};
    std::atomic<int> clients_{0};
    std::atomic<uint32_t> inflight_{0};
    std::atomic<uint64_t> completed_{0};
    std::mutex models_mu_;
    std::vector<ModelRef> models_;  // index = model_id
};

// ---------------------------------------------------------------------------
// Client (one per detect stage; call from one thread)
// ---------------------------------------------------------------------------
class RemoteInferClient {
public:
    struct Config {
        std::string endpoint;
        ModelRef model;
        int timeout_ms = 1000;       // per request and for the hello
        int register_timeout_ms = 30000;  // the daemon may be loading the model (seconds, once)
        int backoff_min_ms = 1000;
        int backoff_max_ms = 30000;
        // Called on every up/down transition: (up, reason).
        std::function<void(bool, const std::string&)> on_state;
    };

    explicit RemoteInferClient(Config cfg);
    ~RemoteInferClient();
    RemoteInferClient(const RemoteInferClient&) = delete;
    RemoteInferClient& operator=(const RemoteInferClient&) = delete;

    // Boxes for one tensor, or nullopt when the daemon is unavailable, late, or
    // reported an error (the detection is dropped). Returns immediately while the
    // connection is backing off.
    std::optional<std::vector<Box>> infer(const float* chw, const Letterbox& lb, float conf,
                                          const std::vector<int>& allow);

    bool connected() const { return fd_ >= 0; }
    uint64_t dropped() const { return dropped_; }

    // Round trips are timed (submit sent to result read, as the worker sees it)
    // and written to stderr every ZM_REMOTE_PROFILE_EVERY answers (default 128,
    // 0 off).

private:
    bool ensureConnected();
    void setTimeout(int ms);
    void fail(const std::string& reason);

    Config cfg_;
    int fd_ = -1;
    uint32_t model_id_ = 0;
    uint32_t seq_ = 0;
    int backoff_ms_ = 0;
    int64_t next_attempt_ms_ = 0;
    bool reported_down_ = false;
    uint64_t dropped_ = 0;
    uint64_t rtt_sum_us_ = 0, rtt_max_us_ = 0;
    uint32_t rtt_n_ = 0;
};

}  // namespace zm::infer
