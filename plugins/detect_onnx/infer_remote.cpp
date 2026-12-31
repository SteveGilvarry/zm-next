#include "infer_remote.hpp"

#include "zm/stream_socket_protocol.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <poll.h>
#include <unistd.h>

namespace zm::infer {

namespace ss = zm::stream_socket;
using json = nlohmann::json;

namespace {

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

void no_sigpipe(int fd) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
    (void)fd;
#endif
}

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

bool write_full(int fd, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    while (len > 0) {
        const ssize_t n = ::send(fd, p, len, kSendFlags);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

bool read_full(int fd, void* data, size_t len) {
    auto* p = static_cast<uint8_t*>(data);
    while (len > 0) {
        const ssize_t n = ::recv(fd, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;  // closed, error, or SO_RCVTIMEO expired
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

bool send_frame(int fd, Msg type, uint32_t seq, const void* a, size_t alen,
                const void* b = nullptr, size_t blen = 0, const void* c = nullptr, size_t clen = 0) {
    ss::Header h{};
    h.length = ss::kHeaderLengthBytes + static_cast<uint32_t>(alen + blen + clen);
    h.version = ss::kProtocolVersion;
    h.type = static_cast<uint8_t>(type);
    h.stream = static_cast<uint8_t>(ss::StreamId::Monitor);
    h.sequence = seq;
    uint8_t hb[ss::kHeaderSize];
    ss::SerializeHeader(h, hb);
    return write_full(fd, hb, sizeof(hb)) && (alen == 0 || write_full(fd, a, alen)) &&
           (blen == 0 || write_full(fd, b, blen)) && (clen == 0 || write_full(fd, c, clen));
}

bool send_json(int fd, Msg type, uint32_t seq, const json& j) {
    const std::string s = j.dump();
    return send_frame(fd, type, seq, s.data(), s.size());
}

bool recv_header(int fd, ss::Header& h) {
    uint8_t hb[ss::kHeaderSize];
    return read_full(fd, hb, sizeof(hb)) && ss::ParseHeader(hb, h);
}

bool recv_frame(int fd, ss::Header& h, std::vector<uint8_t>& body) {
    if (!recv_header(fd, h)) return false;
    body.resize(h.payload_size());
    return body.empty() || read_full(fd, body.data(), body.size());
}

json parse_json(const std::vector<uint8_t>& body) {
    return json::parse(body.begin(), body.end(), nullptr, false);
}

bool peer_uid(int fd, uint32_t& uid) {
#if defined(__linux__)
    ucred cred{};
    socklen_t len = sizeof(cred);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) return false;
    uid = static_cast<uint32_t>(cred.uid);
    return true;
#else
    uid_t u = 0;
    gid_t g = 0;
    if (::getpeereid(fd, &u, &g) != 0) return false;
    uid = static_cast<uint32_t>(u);
    return true;
#endif
}

bool fill_addr(const std::string& path, sockaddr_un& addr) {
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof(addr.sun_path)) return false;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    return true;
}

void set_recv_timeout(int fd, int ms) {
    timeval tv{};
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

// Why a client's model_path may not be handed to the loader, or "" when it may.
// The path comes from a peer the uid check trusts, but it still opens a file and
// allocates a GPU session in the one process every camera depends on.
std::string model_path_problem(const std::string& path) {
    if (path.empty()) return "model_path is required";
    if (path.size() > 4096) return "model_path is too long";
    if (path.find('\0') != std::string::npos) return "model_path contains a NUL byte";
    if (path[0] != '/') return "model_path must be absolute";
    size_t start = 1;
    while (start <= path.size()) {
        const size_t end = std::min(path.find('/', start), path.size());
        if (path.compare(start, end - start, "..") == 0) return "model_path may not contain '..'";
        start = end + 1;
    }
    return "";
}

// Counts something for exactly as long as a scope lives, exceptions included.
struct Counted {
    template <class T> struct Guard {
        std::atomic<T>& n;
        explicit Guard(std::atomic<T>& c) : n(c) { n.fetch_add(1); }
        ~Guard() { n.fetch_sub(1); }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
    };
};

}  // namespace

// ---------------------------------------------------------------------------
// Server
// ---------------------------------------------------------------------------
InferServer::InferServer(Config cfg, LoadFn load, InferFn infer)
    : cfg_(std::move(cfg)), load_(std::move(load)), infer_(std::move(infer)) {}

InferServer::~InferServer() { stop(); }

bool InferServer::start(std::string& error) {
    sockaddr_un addr;
    if (!fill_addr(cfg_.socket_path, addr)) { error = "socket path empty or too long"; return false; }

    // Starting unlinks whatever is at the socket path, so a second daemon (a
    // double spawn) would steal a live daemon's socket and put a second CUDA
    // context on the GPU. An exclusive lock beside the socket stops that; the
    // kernel drops it when this process exits, however it exits. The lock file
    // itself stays: removing it would let a waiter lock a file nobody else sees.
    const std::string lockpath = cfg_.socket_path + ".lock";
    lock_fd_ = ::open(lockpath.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0660);
    if (lock_fd_ < 0 || ::flock(lock_fd_, LOCK_EX | LOCK_NB) != 0) {
        error = (lock_fd_ < 0 ? "cannot open lock " + lockpath + ": " + std::strerror(errno)
                              : "another zm-infer holds the lock " + lockpath);
        if (lock_fd_ >= 0) { ::close(lock_fd_); lock_fd_ = -1; }
        return false;
    }

    listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
        error = std::string("socket: ") + std::strerror(errno);
        ::close(lock_fd_);
        lock_fd_ = -1;
        return false;
    }
    ::unlink(cfg_.socket_path.c_str());
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::chmod(cfg_.socket_path.c_str(), 0660) != 0 || ::listen(listen_fd_, 64) != 0) {
        error = cfg_.socket_path + ": " + std::strerror(errno);
        ::close(listen_fd_);
        listen_fd_ = -1;
        ::close(lock_fd_);
        lock_fd_ = -1;
        return false;
    }
    running_.store(true);
    accept_thread_ = std::thread(&InferServer::acceptLoop, this);
    return true;
}

void InferServer::stop() {
    if (!running_.exchange(false)) return;
    if (accept_thread_.joinable()) accept_thread_.join();
    std::vector<std::thread> threads;
    {
        std::lock_guard<std::mutex> lk(threads_mu_);
        for (int fd : client_fds_) ::shutdown(fd, SHUT_RDWR);  // unblocks each serve()
        threads.swap(client_threads_);
    }
    for (auto& t : threads)
        if (t.joinable()) t.join();
    if (listen_fd_ >= 0) { ::close(listen_fd_); listen_fd_ = -1; }
    ::unlink(cfg_.socket_path.c_str());
    if (lock_fd_ >= 0) { ::close(lock_fd_); lock_fd_ = -1; }  // after the unlink: the next daemon binds fresh
}

void InferServer::acceptLoop() {
    while (running_.load()) {
        pollfd p{listen_fd_, POLLIN, 0};
        if (::poll(&p, 1, 200) <= 0) continue;
        const int fd = ::accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) continue;
        no_sigpipe(fd);
        std::lock_guard<std::mutex> lk(threads_mu_);
        client_fds_.push_back(fd);
        client_threads_.emplace_back(&InferServer::serve, this, fd);
    }
}

void InferServer::serve(int fd) {
    uint32_t uid = 0;
    bool allowed = false;
    if (peer_uid(fd, uid)) {
        allowed = cfg_.allowed_uids.empty()
                      ? uid == static_cast<uint32_t>(::geteuid())
                      : std::find(cfg_.allowed_uids.begin(), cfg_.allowed_uids.end(), uid) != cfg_.allowed_uids.end();
    }
    // Admission: count the peer first, then check, so two at once can't both
    // squeeze under the cap.
    std::string refusal;
    if (allowed && clients_.fetch_add(1) >= static_cast<int>(cfg_.max_clients)) {
        clients_.fetch_sub(1);
        allowed = false;
        refusal = "zm-infer is at its client limit (" + std::to_string(cfg_.max_clients) + ")";
    }
    json hello = {{"protocol", kProtocol}, {"version", cfg_.version}, {"gpu", cfg_.gpu}, {"control_peer", allowed}};
    if (!refusal.empty()) hello["error"] = refusal;
    send_json(fd, Msg::InferHello, 0, hello);

    if (allowed) {
        // Nothing a session does may end the process: this thread runs in the
        // daemon every camera on the GPU depends on, and an exception escaping it
        // would std::terminate it (bad_alloc on a body, a throwing callback).
        try {
            serveSession(fd);
        } catch (...) {
            errors_.fetch_add(1);
        }
        clients_.fetch_sub(1);
    }

    std::lock_guard<std::mutex> lk(threads_mu_);
    client_fds_.erase(std::remove(client_fds_.begin(), client_fds_.end(), fd), client_fds_.end());
    ::close(fd);
}

void InferServer::serveSession(int fd) {
    // A peer gets register_timeout_ms to register. Once it has, reads block for
    // as long as it likes: detection is motion-gated, so a quiet camera may send
    // nothing for hours.
    bool registered = false;
    set_recv_timeout(fd, cfg_.register_timeout_ms);

    // Submits are read straight into `rx` when the server has an allocator
    // (pinned, in zm-infer), sized after registration for the largest legal
    // submit at that net. Anything else, or a submit that doesn't fit, goes to
    // `body`.
    auto release = [this](void* p) { if (p && cfg_.host_free) cfg_.host_free(p); };
    std::unique_ptr<void, decltype(release)> rx(nullptr, release);
    size_t rxCap = 0;

    ss::Header h{};
    std::vector<uint8_t> body;
    std::vector<int> allow;
    std::vector<float> aligned;  // only when a tensor isn't float-aligned in the buffer
    while (running_.load() && recv_header(fd, h)) {
        const auto type = static_cast<Msg>(h.type);
        const size_t n = h.payload_size();
        const uint8_t* bp;
        if (type == Msg::Submit && rx && n <= rxCap) {
            if (n && !read_full(fd, rx.get(), n)) break;
            bp = static_cast<const uint8_t*>(rx.get());
        } else {
            body.resize(n);
            if (n && !read_full(fd, body.data(), n)) break;
            bp = body.data();
        }
        if (type == Msg::Register) {
            const json j = json::parse(bp, bp + n, nullptr, false);
            ModelRef model{"", 0, ""};
            if (j.is_object())
                model = {j.value("model_path", std::string()), j.value("net", 0), j.value("format", std::string())};
            const int net = model.net;
            std::string err = model_path_problem(model.path);
            if (err.empty() && (net < 32 || net > kMaxNet))
                err = "net must be 32.." + std::to_string(kMaxNet);
            if (err.empty()) {
                std::lock_guard<std::mutex> lk(models_mu_);
                if (std::find(models_.begin(), models_.end(), model) == models_.end() &&
                    models_.size() >= cfg_.max_models)
                    err = "zm-infer already serves " + std::to_string(models_.size()) +
                          " models (its limit); refusing another";
            }
            if (err.empty()) {
                try {
                    if (!load_(model, err) && err.empty()) err = "model load failed";
                } catch (const std::exception& e) {
                    err = std::string("model load failed: ") + e.what();
                } catch (...) {
                    err = "model load failed";
                }
            }
            json ack;
            if (err.empty()) {
                std::lock_guard<std::mutex> lk(models_mu_);
                auto it = std::find(models_.begin(), models_.end(), model);
                if (it == models_.end()) {
                    if (models_.size() >= cfg_.max_models) {
                        err = "zm-infer already serves " + std::to_string(models_.size()) +
                              " models (its limit); refusing another";
                    } else {
                        models_.push_back(model);
                        it = models_.end() - 1;
                    }
                }
                if (err.empty()) ack = {{"ok", true}, {"model_id", static_cast<uint32_t>(it - models_.begin())}};
            }
            if (!err.empty()) ack = {{"ok", false}, {"error", err}};
            if (!send_json(fd, Msg::RegisterAck, h.sequence, ack)) break;
            if (err.empty() && !registered) {
                registered = true;
                set_recv_timeout(fd, 0);
            }
            const size_t want = sizeof(SubmitHead) + 4096 * sizeof(int32_t) +
                                static_cast<size_t>(3) * net * net * sizeof(float);
            if (err.empty() && cfg_.host_alloc && want > rxCap) {
                rx.reset();
                rxCap = 0;
                if (void* p = cfg_.host_alloc(want)) { rx.reset(p); rxCap = want; }
            }
        } else if (type == Msg::Submit) {
            requests_.fetch_add(1);
            std::string err;
            std::vector<Box> boxes;
            SubmitHead sh{};
            ModelRef model;
            if (n < sizeof(sh)) {
                err = "short submit";
            } else {
                std::memcpy(&sh, bp, sizeof(sh));
                {
                    std::lock_guard<std::mutex> lk(models_mu_);
                    if (sh.model_id < models_.size()) model = models_[sh.model_id];
                }
                const size_t floats = static_cast<size_t>(3) * sh.net * sh.net;
                const size_t want = sizeof(sh) + sh.n_allow * sizeof(int32_t) + floats * sizeof(float);
                if (model.path.empty()) err = "unknown model_id; register first";
                else if (sh.net != model.net) err = "net does not match the registered model";
                else if (sh.n_allow > 4096 || n != want) err = "submit size mismatch";
            }
            if (err.empty()) {
                allow.resize(sh.n_allow);
                if (sh.n_allow) std::memcpy(allow.data(), bp + sizeof(sh), sh.n_allow * sizeof(int32_t));
                Letterbox lb;
                lb.net = sh.net; lb.src_w = sh.src_w; lb.src_h = sh.src_h;
                lb.scale = sh.scale; lb.pad_x = sh.pad_x; lb.pad_y = sh.pad_y;
                // The tensor follows the allow list (offset 36 + 4n, so float-
                // aligned in any buffer from new or the allocator). Use it in
                // place; copy only if it ever isn't aligned.
                const uint8_t* src = bp + sizeof(sh) + sh.n_allow * sizeof(int32_t);
                const float* chw = reinterpret_cast<const float*>(src);
                if (reinterpret_cast<uintptr_t>(src) % alignof(float)) {
                    aligned.resize(static_cast<size_t>(3) * sh.net * sh.net);
                    std::memcpy(aligned.data(), src, aligned.size() * sizeof(float));
                    chw = aligned.data();
                }
                {
                    Counted::Guard<uint32_t> busy(inflight_);  // visible to the watchdog while it runs
                    try {
                        boxes = infer_(model, chw, lb, sh.conf, allow);
                    } catch (const std::exception& e) {
                        err = e.what();
                    } catch (...) {
                        err = "inference failed";
                    }
                    completed_.fetch_add(1);
                }
                if (!err.empty() && cfg_.on_infer_error) cfg_.on_infer_error(err);
            }
            bool ok;
            if (err.empty()) {
                ResultHead rh{0, static_cast<uint32_t>(boxes.size())};
                std::vector<WireBox> wire(boxes.size());
                for (size_t i = 0; i < boxes.size(); ++i)
                    wire[i] = {boxes[i].x, boxes[i].y, boxes[i].w, boxes[i].h, boxes[i].confidence, boxes[i].class_id};
                ok = send_frame(fd, Msg::Result, h.sequence, &rh, sizeof(rh), wire.data(), wire.size() * sizeof(WireBox));
            } else {
                errors_.fetch_add(1);
                ResultHead rh{1, 0};
                ok = send_frame(fd, Msg::Result, h.sequence, &rh, sizeof(rh), err.data(), err.size());
            }
            if (!ok) break;
        } else if (type == Msg::Ping) {
            size_t models;
            { std::lock_guard<std::mutex> lk(models_mu_); models = models_.size(); }
            if (!send_json(fd, Msg::Pong, h.sequence,
                           {{"clients", clients_.load()}, {"models", models},
                            {"requests", requests_.load()}, {"errors", errors_.load()},
                            {"inflight", inflight_.load()}, {"completed", completed_.load()}}))
                break;
        }
        // Unknown types are skipped, like everywhere on this wire.
    }
}

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------
RemoteInferClient::RemoteInferClient(Config cfg) : cfg_(std::move(cfg)) {}

RemoteInferClient::~RemoteInferClient() {
    if (fd_ >= 0) ::close(fd_);
}

void RemoteInferClient::fail(const std::string& reason) {
    if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
    backoff_ms_ = backoff_ms_ == 0 ? cfg_.backoff_min_ms : std::min(backoff_ms_ * 2, cfg_.backoff_max_ms);
    next_attempt_ms_ = now_ms() + backoff_ms_;
    if (!reported_down_) {
        reported_down_ = true;
        if (cfg_.on_state) cfg_.on_state(false, reason);
    }
}

void RemoteInferClient::setTimeout(int ms) {
    timeval tv{};
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

bool RemoteInferClient::ensureConnected() {
    if (fd_ >= 0) return true;
    if (now_ms() < next_attempt_ms_) return false;

    sockaddr_un addr;
    if (!fill_addr(cfg_.endpoint, addr)) { fail("bad endpoint path"); return false; }
    fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd_ < 0) { fail(std::strerror(errno)); return false; }
    no_sigpipe(fd_);
    setTimeout(cfg_.timeout_ms);
    if (::connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        fail(std::string("connect: ") + std::strerror(errno));
        return false;
    }

    ss::Header h{};
    std::vector<uint8_t> body;
    if (!recv_frame(fd_, h, body) || static_cast<Msg>(h.type) != Msg::InferHello) { fail("no hello from zm-infer"); return false; }
    const json hello = parse_json(body);
    if (!hello.is_object() || hello.value("protocol", 0u) != kProtocol) { fail("zm-infer protocol mismatch"); return false; }
    if (!hello.value("control_peer", false)) {
        fail(hello.value("error", std::string("zm-infer refused this uid")));
        return false;
    }

    setTimeout(cfg_.register_timeout_ms);
    json reg = {{"model_path", cfg_.model.path}, {"net", cfg_.model.net}};
    if (!cfg_.model.format.empty() && cfg_.model.format != "auto") reg["format"] = cfg_.model.format;
    if (!send_json(fd_, Msg::Register, ++seq_, reg) ||
        !recv_frame(fd_, h, body) || static_cast<Msg>(h.type) != Msg::RegisterAck) {
        fail("register: no answer from zm-infer");
        return false;
    }
    setTimeout(cfg_.timeout_ms);
    const json ack = parse_json(body);
    if (!ack.is_object() || !ack.value("ok", false)) {
        fail("register: " + (ack.is_object() ? ack.value("error", std::string("rejected")) : std::string("bad answer")));
        return false;
    }
    model_id_ = ack.value("model_id", 0u);
    backoff_ms_ = 0;
    if (reported_down_) {
        reported_down_ = false;
        if (cfg_.on_state) cfg_.on_state(true, "connected");
    }
    return true;
}

std::optional<std::vector<Box>> RemoteInferClient::infer(const float* chw, const Letterbox& lb, float conf,
                                                         const std::vector<int>& allow) {
    if (!chw || lb.net != cfg_.model.net || !ensureConnected()) { ++dropped_; return std::nullopt; }

    SubmitHead sh{};
    sh.model_id = model_id_;
    sh.conf = conf;
    sh.net = lb.net; sh.src_w = lb.src_w; sh.src_h = lb.src_h;
    sh.scale = lb.scale; sh.pad_x = lb.pad_x; sh.pad_y = lb.pad_y;
    sh.n_allow = static_cast<uint32_t>(allow.size());
    const uint32_t seq = ++seq_;
    const size_t floats = static_cast<size_t>(3) * lb.net * lb.net;
    if (!send_frame(fd_, Msg::Submit, seq, &sh, sizeof(sh), allow.data(), allow.size() * sizeof(int32_t),
                    chw, floats * sizeof(float))) {
        fail("send failed or timed out");
        ++dropped_;
        return std::nullopt;
    }

    const auto t0 = std::chrono::steady_clock::now();
    ss::Header h{};
    std::vector<uint8_t> body;
    // A late Result for an earlier request can't arrive: a timeout closes the socket.
    if (!recv_frame(fd_, h, body) || static_cast<Msg>(h.type) != Msg::Result || h.sequence != seq ||
        body.size() < sizeof(ResultHead)) {
        fail("no result within " + std::to_string(cfg_.timeout_ms) + " ms");
        ++dropped_;
        return std::nullopt;
    }
    ResultHead rh{};
    std::memcpy(&rh, body.data(), sizeof(rh));
    if (rh.status != 0 || body.size() != sizeof(rh) + rh.count * sizeof(WireBox)) {
        ++dropped_;  // the daemon answered: stay connected, drop this one
        return std::nullopt;
    }
    static const uint32_t profileEvery = [] {
        const char* e = std::getenv("ZM_REMOTE_PROFILE_EVERY");
        const long v = e ? std::atol(e) : 128;
        return v < 0 ? 0u : static_cast<uint32_t>(v);
    }();
    if (profileEvery) {
        const auto us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        rtt_sum_us_ += us;
        rtt_max_us_ = std::max(rtt_max_us_, us);
        if (++rtt_n_ >= profileEvery) {
            std::fprintf(stderr, "[zm-infer client] submit->result us mean/max = %llu/%llu (n=%u)\n",
                         static_cast<unsigned long long>(rtt_sum_us_ / rtt_n_),
                         static_cast<unsigned long long>(rtt_max_us_), rtt_n_);
            rtt_sum_us_ = rtt_max_us_ = 0;
            rtt_n_ = 0;
        }
    }
    std::vector<Box> boxes(rh.count);
    for (uint32_t i = 0; i < rh.count; ++i) {
        WireBox w{};
        std::memcpy(&w, body.data() + sizeof(rh) + i * sizeof(WireBox), sizeof(w));
        boxes[i].x = w.x; boxes[i].y = w.y; boxes[i].w = w.w; boxes[i].h = w.h;
        boxes[i].confidence = w.confidence; boxes[i].class_id = w.class_id;
    }
    return boxes;
}

}  // namespace zm::infer
