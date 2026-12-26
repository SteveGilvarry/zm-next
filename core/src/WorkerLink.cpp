// net_compat.hpp pulls in <winsock2.h> on Windows and must precede any header
// that could include <windows.h>, so it goes first.
#include "zm/net_compat.hpp"

#include "zm/WorkerLink.hpp"
#include "zm/Redactor.hpp"
#include "zm/stream_socket_protocol.hpp"

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#include "zm/win_identity.hpp"
#else
#include <sys/types.h>
#endif
#include <csignal>
#include <cstring>
#include <chrono>
#include <algorithm>
#include <iostream>

namespace zm {

namespace ss = zm::stream_socket;
using json = nlohmann::json;

namespace {

int64_t now_usec() {
    // Portable wall-clock microseconds (replaces POSIX clock_gettime(CLOCK_REALTIME)).
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

uint32_t get_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// zm-next internal stream kind (1 = video, 2 = audio; matches the proto
// STREAM_KIND_* values the producers pass) → canonical wire StreamId.
uint8_t wire_stream(uint32_t internal) {
    return internal == 2u ? static_cast<uint8_t>(ss::StreamId::Audio)
                          : static_cast<uint8_t>(ss::StreamId::Video);
}

// Minimal base64 decoder: the capture plugin base64-encodes codec extradata in
// its StreamMetadata event; core is FFmpeg-free so we decode it here.
std::vector<uint8_t> base64_decode(const std::string& in) {
    static const auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::vector<uint8_t> out;
    int buf = 0, bits = 0;
    for (char c : in) {
        if (c == '=') break;
        int v = val(c);
        if (v < 0) continue;
        buf = (buf << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((buf >> bits) & 0xff));
        }
    }
    return out;
}

// Map a plugin EventBus event onto a canonical/extension EVENT code. Lifecycle
// "type"s map to their canonical codes; motion/zone/detection → DETECTION;
// description → DESCRIPTION; the EventClip "event" → RECORDING_SAVED. Anything
// else stays 0 (unspecified) and is still forwarded with its raw JSON.
uint16_t map_event_code(const std::string& type, const std::string& event) {
    if (type == "connection_failed")      return ss::kEventConnectionFailed;
    if (type == "connection_restored")    return ss::kEventConnectionRestored;
    if (type == "prime_capture_failed")   return ss::kEventPrimeCaptureFailed;
    if (type == "prime_capture_restored") return ss::kEventPrimeCaptureRestored;
    if (type == "capture_failed")         return ss::kEventCaptureFailed;
    if (type == "capture_resumed")        return ss::kEventCaptureResumed;
    if (type == "state_changed")          return ss::kEventStateChanged;
    if (type == "motion" || type == "zone_motion" || type == "detection")
        return ss::kEventDetection;
    if (type == "description")            return ss::kEventDescription;
    if (type == "review_assets")          return ss::kEventReviewAssets;
    if (event == "EventClip")             return ss::kEventRecordingSaved;
    if (event == "RecordingOpening")      return ss::kEventRecordingOpening;
    if (event == "EventSnapshot")         return ss::kEventSnapshotSaved;
    if (type == "worker_state")           return ss::kEventWorkerState;
    if (type == "stream_auth_failed")     return ss::kEventStreamAuthFailed;
    if (type == "worker_degraded")        return ss::kEventWorkerDegraded;
    return 0;
}

// zm-next extension codes (0x03xx analysis, 0x04xx worker status) carry their
// payload in the JSON detail TLV; canonical lifecycle codes put it in `message`.
bool carries_json_detail(uint16_t code) {
    const uint16_t range = code & 0xFF00;
    return range == 0x0300 || range == 0x0400;
}

// Status events describe the monitor's current condition and replace the
// on-connect snapshot; analysis events (0x03xx) are a stream of happenings.
bool is_status_code(uint16_t code) {
    return code != 0 && code != ss::kEventSnapshot && (code & 0xFF00) != 0x0300;
}

// Reads of a message a client sent. Any peer the socket admits can send any type
// here; a wrong one counts as absent.
bool flag_or(const json& j, const char* key, bool fallback) {
    auto it = j.find(key);
    return it != j.end() && it->is_boolean() ? it->get<bool>() : fallback;
}
std::string string_or(const json& j, const char* key, std::string fallback) {
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::move(fallback);
}
uint64_t uint_or(const json& j, const char* key, uint64_t fallback) {
    auto it = j.find(key);
    return it != j.end() && it->is_number_unsigned() ? it->get<uint64_t>() : fallback;
}

#if !defined(_WIN32)
// The connecting process's uid from kernel credentials; false if unavailable.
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
#endif

} // namespace

WorkerLink::WorkerLink(uint32_t monitor_id, std::string socket_path)
    : monitor_id_(monitor_id), socket_path_(std::move(socket_path)) {}

WorkerLink::WorkerLink(uint32_t monitor_id, std::string socket_path, Config cfg)
    : monitor_id_(monitor_id), socket_path_(std::move(socket_path)), cfg_(std::move(cfg)) {}

WorkerLink::~WorkerLink() {
    stop();
}

void WorkerLink::setCommandHandler(CommandHandler handler) {
    handler_ = std::move(handler);
}

void WorkerLink::setTalkbackHandler(TalkbackHandler handler) {
    talkbackHandler_ = std::move(handler);
}

void WorkerLink::setWorkerHello(const std::string& public_json, const std::string& control_extra_json) {
    std::lock_guard<std::mutex> lock(mutex_);
    hello_public_json_ = public_json;
    hello_control_extra_json_ = control_extra_json;
}

bool WorkerLink::start() {
#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);   // no SIGPIPE on Windows
#endif
    zm_net_init();                   // WSAStartup on Windows; no-op on POSIX

    if (socket_path_.size() >= sizeof(sockaddr_un{}.sun_path)) {
        std::cerr << "[WorkerLink] socket path too long: " << socket_path_ << std::endl;
        return false;
    }

    listen_fd_ = static_cast<int>(::socket(AF_UNIX, SOCK_STREAM, 0));
    if (listen_fd_ < 0) {
        std::cerr << "[WorkerLink] socket() failed: " << zm_strerror(zm_last_error()) << std::endl;
        return false;
    }
    zm_unlink(socket_path_.c_str());

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    // Length checked above; addr is zeroed, so the path stays NUL-terminated.
    std::memcpy(addr.sun_path, socket_path_.data(), socket_path_.size());
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "[WorkerLink] bind(" << socket_path_ << ") failed: "
                  << zm_strerror(zm_last_error()) << std::endl;
        zm_closefd(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
#ifndef _WIN32
    ::chmod(socket_path_.c_str(), 0660);   // AF_UNIX file perms; N/A on Windows
#endif
    if (::listen(listen_fd_, 8) < 0) {
        std::cerr << "[WorkerLink] listen() failed: " << zm_strerror(zm_last_error()) << std::endl;
        zm_closefd(listen_fd_);
        listen_fd_ = -1;
        zm_unlink(socket_path_.c_str());
        return false;
    }

    if (!zm_wake_open(wake_fds_))
        std::cerr << "[WorkerLink] no wake-up channel; large frames may lag" << std::endl;
    wake_pending_.store(false);
    last_stats_ = std::chrono::steady_clock::now();
    running_.store(true);
    thread_ = std::thread(&WorkerLink::runLoop, this);
    std::cerr << "[WorkerLink] listening on " << socket_path_
              << " (monitor " << monitor_id_ << ")" << std::endl;
    return true;
}

void WorkerLink::stop() {
    if (!running_.exchange(false)) {
        if (listen_fd_ >= 0) {
            zm_closefd(listen_fd_);
            listen_fd_ = -1;
            zm_unlink(socket_path_.c_str());
        }
        return;
    }

    if (thread_.joinable())
        thread_.join();
    sayBye();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [fd, c] : clients_)
            zm_closefd(fd);
        clients_.clear();
        countMediaClients();
        zm_wake_close(wake_fds_);
    }
    if (listen_fd_ >= 0) {
        zm_closefd(listen_fd_);
        listen_fd_ = -1;
    }
    zm_unlink(socket_path_.c_str());
}

// The last events (a recording being closed) may still be queued. Give each
// client a moment to take them; one that isn't reading is not waited for longer.
void WorkerLink::sayBye() {
    std::lock_guard<std::mutex> lock(mutex_);
    MessagePtr bye = makeControl(static_cast<uint8_t>(ss::MessageType::Bye),
                                 static_cast<uint8_t>(ss::StreamId::Video),
                                 /*flags=*/0, /*sequence=*/0, /*pts_us=*/0, /*body=*/{});
    for (auto& [fd, c] : clients_) {
        const auto first = c.queue.begin() + (c.front_offset > 0 ? 1 : 0);
        c.queue.erase(std::remove_if(first, c.queue.end(), [](const MessagePtr& m) { return !m->control; }),
                      c.queue.end());
        c.queue.push_back(bye);
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (std::chrono::steady_clock::now() < until) {
        std::vector<pollfd> waiting;
        for (auto& [fd, c] : clients_) {
            if (!c.dead) onClientWritable(c);
            if (c.dead || c.queue.empty()) continue;
            pollfd p{};
            p.fd = static_cast<decltype(p.fd)>(fd);
            p.events = POLLOUT;
            waiting.push_back(p);
        }
        if (waiting.empty()) return;
        zm_poll(waiting.data(), static_cast<unsigned long>(waiting.size()), 50);
    }
}

WorkerLink::MessagePtr WorkerLink::makeControl(uint8_t type, uint8_t stream, uint8_t flags,
                                              uint32_t sequence, int64_t pts_us,
                                              std::vector<uint8_t> body, bool control) {
    auto msg = std::make_shared<Message>();
    ss::Header h{};
    h.length = ss::kHeaderLengthBytes + static_cast<uint32_t>(body.size());
    h.version = ss::kProtocolVersion;
    h.type = type;
    h.stream = stream;
    h.flags = flags;
    h.sequence = sequence;
    h.generation = generation_;
    h.pts_us = static_cast<uint64_t>(pts_us);
    msg->prefix.resize(ss::kHeaderSize + body.size());
    ss::SerializeHeader(h, msg->prefix.data());
    if (!body.empty())
        std::memcpy(msg->prefix.data() + ss::kHeaderSize, body.data(), body.size());
    msg->payload = nullptr;
    msg->control = control;
    return msg;
}

WorkerLink::MessagePtr WorkerLink::makeMedia(uint8_t type, uint8_t stream, uint8_t flags,
                                            uint32_t sequence, int64_t pts_us,
                                            std::shared_ptr<const std::vector<uint8_t>> payload) {
    auto msg = std::make_shared<Message>();
    const uint32_t payload_len = payload ? static_cast<uint32_t>(payload->size()) : 0;
    ss::Header h{};
    h.length = ss::kHeaderLengthBytes + payload_len;
    h.version = ss::kProtocolVersion;
    h.type = type;
    h.stream = stream;
    h.flags = flags;
    h.sequence = sequence;
    h.generation = generation_;
    h.pts_us = static_cast<uint64_t>(pts_us);
    msg->prefix.resize(ss::kHeaderSize);
    ss::SerializeHeader(h, msg->prefix.data());
    msg->payload = std::move(payload);
    msg->control = false;
    return msg;
}

void WorkerLink::enqueue(const MessagePtr& msg, bool video, bool audio, bool events) {
    // Caller holds mutex_.
    bool unfinished = false;
    for (auto& [fd, c] : clients_) {
        if (c.dead) continue;
        bool wanted = (video && c.want_video) || (audio && c.want_audio) ||
                      (events && c.want_events) || msg->control;
        if (!wanted) continue;

        // Bounded queue: drop the oldest media on overflow. Never a control message,
        // and never the front message once part of it is on the wire.
        auto full = [&] {
            return c.queue.size() >= cfg_.queue_max_msgs ||
                   c.queued_bytes + msg->wire_size() > cfg_.queue_max_bytes;
        };
        for (size_t i = c.front_offset > 0 ? 1 : 0; full() && i < c.queue.size();) {
            if (c.queue[i]->control) { ++i; continue; }
            c.queued_bytes -= c.queue[i]->wire_size();
            c.queue.erase(c.queue.begin() + static_cast<std::ptrdiff_t>(i));
            ++c.dropped;
        }
        // Nothing left to drop: a control message still goes in, media doesn't.
        if (full() && !msg->control && !c.queue.empty()) { ++c.dropped; continue; }
        c.queue.push_back(msg);
        c.queued_bytes += msg->wire_size();
        onClientWritable(c);
        unfinished |= !c.queue.empty();
    }
    reapDead();
    // runLoop may be asleep without watching for room in this client's socket.
    if (unfinished && !wake_pending_.exchange(true) && zm_wake_write(wake_fds_[1]) < 0) { /* it wakes by itself */ }
}

void WorkerLink::runLoop() {
    while (running_.load()) {
        // Build pollfd entries via explicit field assignment: on Windows pollfd.fd
        // is a SOCKET (unsigned) and the POLLIN/POLLOUT macros are ints, so a
        // brace-init would be a narrowing conversion and fail to compile under MSVC.
        std::vector<pollfd> pfds;
        auto make_pollfd = [](int fd, short events) {
            pollfd p{};
            p.fd = static_cast<decltype(p.fd)>(fd);
            p.events = events;
            p.revents = 0;
            return p;
        };
        pfds.push_back(make_pollfd(listen_fd_, POLLIN));
        pfds.push_back(make_pollfd(wake_fds_[0], POLLIN));
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& [fd, c] : clients_) {
                short ev = POLLIN;
                if (!c.queue.empty()) ev |= POLLOUT;
                pfds.push_back(make_pollfd(fd, ev));
            }
        }

        int rc = zm_poll(pfds.data(), static_cast<unsigned long>(pfds.size()), 200);
        if (rc < 0) {
            if (zm_last_error() == ZM_EINTR) continue;
            break;
        }

        if (rc > 0 && (pfds[1].revents & POLLIN)) {
            char drain[64];
            while (zm_wake_read(wake_fds_[0], drain, sizeof(drain)) > 0) {}
            wake_pending_.store(false);   // after the drain, or a byte could be lost with it still set
        }
        if (rc > 0 && (pfds[0].revents & POLLIN))
            acceptClient();

        std::vector<std::function<void()>> deferred;
        {
        std::lock_guard<std::mutex> lock(mutex_);
        if (rc > 0) {
            for (size_t i = 2; i < pfds.size(); ++i) {
                int fd = static_cast<int>(pfds[i].fd);
                auto it = clients_.find(fd);
                if (it == clients_.end()) continue;
                Client& c = it->second;  // stable: we never erase mid-loop, only mark dead
                if (pfds[i].revents & (POLLHUP | POLLERR)) { c.dead = true; continue; }
                if (pfds[i].revents & POLLIN)  onClientReadable(c);
                if (!c.dead && (pfds[i].revents & POLLOUT)) onClientWritable(c);
            }
        }

        // Periodic per-consumer Stats so the daemon can observe liveness + drops.
        // Runs every iteration (including poll timeouts) so an idle consumer still
        // gets stats.
        auto now = std::chrono::steady_clock::now();
        for (auto& [fd, c] : clients_) {
            if (c.queue.empty()) {
                c.last_progress = now;
            } else if (now - c.last_progress > cfg_.stall_timeout) {
                std::cerr << "[WorkerLink] disconnecting a client that stopped reading" << std::endl;
                c.dead = true;
            }
        }
        if (now - last_stats_ >= cfg_.stats_interval) {
            const auto rates = rates_.take(std::chrono::duration<double>(now - last_stats_).count(),
                                           capture_stream_.load());
            last_stats_ = now;
            for (auto& [fd, c] : clients_) {
                if (c.dead) continue;
                std::vector<uint8_t> body = ss::BuildStats(c.sent, c.dropped);
                ss::AppendStatsRates(body, rates.capture, rates.analysis);
                MessagePtr st = makeControl(static_cast<uint8_t>(ss::MessageType::Stats),
                                            static_cast<uint8_t>(ss::StreamId::Video),
                                            /*flags=*/0, /*sequence=*/0, /*pts_us=*/0,
                                            std::move(body),
                                            /*control=*/false);
                c.queue.push_back(st);
                c.queued_bytes += st->wire_size();
                onClientWritable(c);
            }
        }
        reapDead();
        deferred.swap(deferred_);
        }

        // Command / talkback handlers run without mutex_ held (see deferred_).
        for (auto& fn : deferred) {
            try {
                fn();
            } catch (const std::exception& e) {
                std::cerr << "[WorkerLink] client message failed: " << e.what() << std::endl;
            }
        }
    }
}

void WorkerLink::acceptClient() {
    int cfd = static_cast<int>(::accept(listen_fd_, nullptr, nullptr));
    if (cfd < 0) return;

    std::lock_guard<std::mutex> lock(mutex_);
    // Non-blocking: media is written on the capture thread, so a client that
    // stops reading must cost it nothing.
    if (clients_.size() >= cfg_.max_clients || !zm_set_nonblocking(cfd)) {
        zm_closefd(cfd);
        return;
    }
    Client c;
    c.fd = cfd;
    c.last_progress = std::chrono::steady_clock::now();
    // Control is decided once, from kernel credentials, when the peer connects.
    // A peer whose uid (SID on Windows) can't be read is an observer.
#if defined(_WIN32)
    if (zm::peer_sid(static_cast<uintptr_t>(cfd), c.sid)) {
        const auto& allowed = cfg_.control_sids;
        c.control = allowed.empty()
                        ? c.sid == zm::own_sid()
                        : std::find(allowed.begin(), allowed.end(), c.sid) != allowed.end();
    }
#else
    if (peer_uid(cfd, c.uid)) {
        const auto& allowed = cfg_.control_uids;
        c.control = allowed.empty()
                        ? c.uid == zm_own_uid()
                        : std::find(allowed.begin(), allowed.end(), c.uid) != allowed.end();
    }
#endif
    // Canonical consumers (zm-api, zmc-style) send no client->server messages, so
    // fan out everything by default; the optional Subscribe extension can narrow
    // it later. New consumers get HELLO(s), then the current-status snapshot, then
    // the cached keyframe so they can initialize and render immediately.
    c.want_video = true;
    c.want_audio = true;
    c.want_events = true;
    auto push = [&c](const MessagePtr& m) {
        if (!m) return;
        c.queue.push_back(m);
        c.queued_bytes += m->wire_size();
    };
    // Worker hello first, tailored to whether this peer may control the worker.
    if (!hello_public_json_.empty()) {
        json hello = json::parse(hello_public_json_, nullptr, false);
        if (hello.is_object()) {
            if (c.control) {
                json extra = json::parse(hello_control_extra_json_, nullptr, false);
                if (extra.is_object()) hello.update(extra);
            }
            hello["control_peer"] = c.control;
            const std::string body = hello.dump();
            push(makeControl(static_cast<uint8_t>(ss::MessageType::WorkerHello),
                             static_cast<uint8_t>(ss::StreamId::Monitor),
                             /*flags=*/0, /*sequence=*/0, /*pts_us=*/0,
                             std::vector<uint8_t>(body.begin(), body.end())));
        }
    }
    push(hello_video_);
    push(hello_audio_);
    push(worker_state_);
    push(alarm_state_);
    push(snapshot_);
    push(keyframe_);
    auto [it, _] = clients_.emplace(cfd, std::move(c));
    countMediaClients();
    onClientWritable(it->second);
}

void WorkerLink::onClientReadable(Client& c) {
    char buf[4096];
    ssize_t n = zm_readfd(c.fd, buf, sizeof(buf));
    if (n < 0) {
        const int err = zm_last_error();
        if (err == ZM_EAGAIN || err == ZM_EWOULDBLOCK || err == ZM_EINTR) return;
    }
    if (n <= 0) { c.dead = true; return; }
    c.inbuf.append(buf, static_cast<size_t>(n));

    // Parse as many complete wire units as are buffered. Inbound frames use the
    // canonical 24-byte header with zm-next control extension message types.
    while (c.inbuf.size() >= ss::kHeaderSize) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(c.inbuf.data());
        ss::Header h{};
        if (!ss::ParseHeader(p, h)) { c.dead = true; return; }  // corrupt stream
        const size_t payload_len = h.payload_size();
        const size_t need = ss::kHeaderSize + payload_len;
        if (c.inbuf.size() < need) break;

        const char* body = c.inbuf.data() + ss::kHeaderSize;
        switch (static_cast<ss::MessageType>(h.type)) {
            case ss::MessageType::Subscribe: {
                json j = json::parse(body, body + payload_len, nullptr, false);
                if (j.is_object()) {
                    const bool had_video = c.want_video;
                    c.want_video = flag_or(j, "video", true);
                    c.want_audio = flag_or(j, "audio", true);
                    c.want_events = flag_or(j, "events", true);
                    countMediaClients();
                    // Replay the cached Hello(s) for the just-subscribed streams.
                    auto push = [&c](const MessagePtr& m) {
                        if (!m) return;
                        c.queue.push_back(m);
                        c.queued_bytes += m->wire_size();
                    };
                    if (c.want_video) push(hello_video_);
                    if (c.want_audio) push(hello_audio_);
                    // A viewer just joined: start on a picture, as a new connection does.
                    if (c.want_video && !had_video) push(keyframe_);
                    onClientWritable(c);
                }
                break;
            }
            case ss::MessageType::Command: {
                json j = json::parse(body, body + payload_len, nullptr, false);
                std::string name;
                uint64_t request_id = 0;
                const bool valid = j.is_object();
                if (valid) {
                    // Accept either {"cmd":...} (zm-api plugin-targeted commands) or
                    // {"name":...,"args":...} (core control). Pass the FULL payload
                    // JSON to the handler so plugin commands keep every field.
                    name = string_or(j, "cmd", string_or(j, "name", {}));
                    request_id = uint_or(j, "request_id", 0);
                }
                // Run the handler after runLoop drops mutex_ (see deferred_), then
                // queue the Response for this client if it is still connected.
                // Observers are answered "forbidden" and never reach the handler.
                deferred_.push_back([this, fd = c.fd, valid, control = c.control, name, request_id,
                                     raw = std::string(body, payload_len)] {
                    CommandResult r{false, "bad command", ""};
                    if (!control) {
                        r = {false, "forbidden", ""};
                    } else if (valid) {
                        try {
                            if (handler_) r = handler_(name, raw);
                            else r = {false, "no command handler", ""};
                        } catch (const std::exception& e) {
                            r = {false, std::string("bad command: ") + e.what(), ""};
                        }
                    }
                    json resp = {{"request_id", request_id}, {"ok", r.ok},
                                 {"message", r.message}, {"data", r.data_json}};
                    // Replace, not throw on, text that isn't UTF-8.
                    std::string rs = resp.dump(-1, ' ', false, json::error_handler_t::replace);
                    MessagePtr out = makeControl(static_cast<uint8_t>(ss::MessageType::Response),
                                                 static_cast<uint8_t>(ss::StreamId::Monitor),
                                                 /*flags=*/0, /*sequence=*/0, /*pts_us=*/0,
                                                 std::vector<uint8_t>(rs.begin(), rs.end()));
                    std::lock_guard<std::mutex> lock(mutex_);
                    auto it = clients_.find(fd);
                    if (it == clients_.end() || it->second.dead) return;
                    it->second.queue.push_back(out);
                    it->second.queued_bytes += out->wire_size();
                    onClientWritable(it->second);
                });
                break;
            }
            case ss::MessageType::Talkback: {
                // Payload = [u32 codec_le][raw audio]; pts in the header. Deferred
                // like commands: the handler may publish events. Observers can't
                // talk through the camera speaker; their audio is dropped.
                if (talkbackHandler_ && c.control && payload_len >= 4) {
                    uint32_t codec = get_u32_le(reinterpret_cast<const uint8_t*>(body));
                    deferred_.push_back([this, codec, pts = static_cast<int64_t>(h.pts_us),
                                         data = std::string(body + 4, payload_len - 4)] {
                        talkbackHandler_(codec, pts, data);
                    });
                }
                break;
            }
            default:
                break;  // ignore other / unknown inbound types
        }
        c.inbuf.erase(0, need);
    }
}

void WorkerLink::onClientWritable(Client& c) {
    while (!c.queue.empty()) {
        const MessagePtr& msg = c.queue.front();
        const size_t prefix_sz = msg->prefix.size();
        const size_t payload_sz = msg->payload ? msg->payload->size() : 0;
        const size_t total = prefix_sz + payload_sz;

        // Assemble up to two iovecs for the not-yet-written tail of this message.
        iovec iov[2];
        int iovcnt = 0;
        size_t off = c.front_offset;
        if (off < prefix_sz) {
            iov[iovcnt].iov_base = const_cast<uint8_t*>(msg->prefix.data() + off);
            iov[iovcnt].iov_len = prefix_sz - off;
            ++iovcnt;
            if (payload_sz) {
                iov[iovcnt].iov_base = const_cast<uint8_t*>(msg->payload->data());
                iov[iovcnt].iov_len = payload_sz;
                ++iovcnt;
            }
        } else {
            size_t poff = off - prefix_sz;
            iov[iovcnt].iov_base = const_cast<uint8_t*>(msg->payload->data() + poff);
            iov[iovcnt].iov_len = payload_sz - poff;
            ++iovcnt;
        }

        ssize_t w = zm_writev(c.fd, iov, iovcnt);
        if (w < 0) {
            const int err = zm_last_error();
            if (err == ZM_EAGAIN || err == ZM_EWOULDBLOCK) return; // retry on next POLLOUT
            if (err == ZM_EINTR) continue;
            c.dead = true;
            return;
        }
        c.front_offset += static_cast<size_t>(w);
        c.last_progress = std::chrono::steady_clock::now();
        if (c.front_offset >= total) {
            c.front_offset = 0;
            c.queued_bytes -= msg->wire_size();
            ++c.sent;
            c.queue.pop_front();
        } else {
            return; // partial write; resume on next POLLOUT
        }
    }
}

void WorkerLink::countMediaClients() {
    size_t n = 0;
    for (const auto& [fd, c] : clients_)
        if (!c.dead && (c.want_video || c.want_audio)) ++n;
    media_clients_.store(n, std::memory_order_relaxed);
}

void WorkerLink::reapDead() {
    // Caller holds mutex_. Erase clients marked dead by an I/O failure or hangup.
    for (auto it = clients_.begin(); it != clients_.end();) {
        if (it->second.dead) {
            zm_closefd(it->first);
            it = clients_.erase(it);
        } else {
            ++it;
        }
    }
    countMediaClients();
}

void WorkerLink::publishEventJson(const std::string& unredacted_event_json) {
    if (!running_.load()) return;
    const std::string raw_event_json = Redactor::instance().applyToEvent(unredacted_event_json);

    json j = json::parse(raw_event_json, nullptr, /*allow_exceptions=*/false);
    const bool obj = !j.is_discarded() && j.is_object();

    // The capture plugin's StreamMetadata event carries codec parameters; turn it
    // into a Hello (the media handshake) rather than a generic Event.
    if (obj && j.value("event", std::string{}) == "StreamMetadata") {
        // Only the carried capture stream may set the socket's HELLO; another
        // stream's parameters would replace it and bump the generation.
        if (j.contains("stream_id") && j["stream_id"].is_number_unsigned() &&
            !carriesCaptureStream(j["stream_id"].get<uint32_t>()))
            return;
        std::vector<uint8_t> extradata;
        if (j.contains("extradata") && j["extradata"].is_string())
            extradata = base64_decode(j["extradata"].get<std::string>());
        const bool isAudio = (j.value("media", std::string("video")) == "audio");
        setStreamParams(/*stream=*/isAudio ? 2u : 1u,
                        static_cast<uint32_t>(j.value("codec_id", 0)),
                        extradata.data(), extradata.size(),
                        static_cast<uint32_t>(j.value("width", 0)),
                        static_cast<uint32_t>(j.value("height", 0)),
                        /*fps_num=*/0, /*fps_den=*/0,
                        static_cast<uint32_t>(j.value("sample_rate", 0)),
                        static_cast<uint32_t>(j.value("channels", 0)));
        return;
    }

    const std::string type = (obj && j.contains("type") && j["type"].is_string())
                                 ? j["type"].get<std::string>() : "";
    const std::string event = (obj && j.contains("event") && j["event"].is_string())
                                  ? j["event"].get<std::string>() : "";

    ss::MonitorEvent ev;
    ev.code = map_event_code(type, event);
    ev.wall_clock_us = static_cast<uint64_t>(now_usec());
    ev.has_wall_clock = true;
    // Lifecycle events surface human-readable detail in `message`; analysis/AI
    // events carry their structured payload in the JSON detail TLV.
    if (ev.code == ss::kEventStateChanged && obj && j.contains("state_id")) {
        // The alarm state, in the canonical TLVs zmc sends: ids and name, with
        // the cause as the message. The whole JSON goes along as detail for
        // consumers that want the score and whether it was forced.
        ev.state_id = j.value("state_id", 0u);            ev.has_state_id = true;
        ev.prev_state_id = j.value("prev_state_id", 0u);  ev.has_prev_state_id = true;
        ev.state_name = j.value("state", std::string());
        ev.message = j.value("cause", std::string());
        ev.json_detail = raw_event_json;
    } else if (carries_json_detail(ev.code))
        ev.json_detail = raw_event_json;
    else
        ev.message = raw_event_json;

    // Lifecycle/health and worker status events represent current monitor status,
    // so cache the latest as the connect-time snapshot. Detection/description/
    // recording are per-event streams (not "status") and must not clobber it.
    const bool is_health = is_status_code(ev.code);

    std::lock_guard<std::mutex> lock(mutex_);
    MessagePtr msg = makeControl(static_cast<uint8_t>(ss::MessageType::Event),
                                 static_cast<uint8_t>(ss::StreamId::Monitor),
                                 /*flags=*/0, event_sequence_++, /*pts_us=*/0,
                                 ss::BuildEvent(ev));
    enqueue(msg, /*video=*/false, /*audio=*/false, /*events=*/true);
    // worker_state has its own slot so it doesn't hide the latest stream health.
    // So does the alarm state.
    if (ev.code == ss::kEventWorkerState) worker_state_ = msg;
    else if (ev.code == ss::kEventStateChanged) alarm_state_ = msg;
    else if (is_health) snapshot_ = msg;
}

void WorkerLink::setSnapshotJson(const std::string& raw_event_json) {
    ss::MonitorEvent ev;
    ev.code = ss::kEventSnapshot;
    ev.wall_clock_us = static_cast<uint64_t>(now_usec());
    ev.has_wall_clock = true;
    ev.message = raw_event_json;

    std::lock_guard<std::mutex> lock(mutex_);
    // Tagged with the current event sequence as a baseline; cached, not broadcast.
    snapshot_ = makeControl(static_cast<uint8_t>(ss::MessageType::Event),
                            static_cast<uint8_t>(ss::StreamId::Monitor),
                            /*flags=*/0, event_sequence_, /*pts_us=*/0,
                            ss::BuildEvent(ev));
}

void WorkerLink::forgetPipeline() {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_.reset();
    keyframe_.reset();
}

void WorkerLink::setStreamParams(uint32_t stream, uint32_t codec_id,
                                 const uint8_t* extradata, size_t extradata_len,
                                 uint32_t width, uint32_t height,
                                 uint32_t fps_num, uint32_t fps_den,
                                 uint32_t sample_rate, uint32_t channels) {
    std::vector<uint8_t> body = ss::BuildHello(codec_id, extradata, extradata_len,
                                               width, height, fps_num, fps_den,
                                               sample_rate, channels);
    const uint8_t wstream = wire_stream(stream);
    const bool isAudio = (wstream == static_cast<uint8_t>(ss::StreamId::Audio));

    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<uint8_t>& cached = isAudio ? hello_audio_body_ : hello_video_body_;
    if (body == cached) return;  // no change: don't bump generation / re-broadcast

    const bool reconfigure = !cached.empty();
    if (reconfigure) {
        ++generation_;
        sequence_[0] = sequence_[1] = 0;
        keyframe_.reset();
    }
    cached = body;
    MessagePtr hello = makeControl(static_cast<uint8_t>(ss::MessageType::Hello),
                                   wstream, /*flags=*/0, /*sequence=*/0, /*pts_us=*/0,
                                   std::vector<uint8_t>(body));
    (isAudio ? hello_audio_ : hello_video_) = hello;
    enqueue(hello, /*video=*/!isAudio, /*audio=*/isAudio, /*events=*/false);

    // Re-issue the other stream's HELLO so both carry the new generation.
    if (reconfigure) {
        if (isAudio && !hello_video_body_.empty()) {
            hello_video_ = makeControl(static_cast<uint8_t>(ss::MessageType::Hello),
                                       static_cast<uint8_t>(ss::StreamId::Video),
                                       0, 0, 0, std::vector<uint8_t>(hello_video_body_));
            enqueue(hello_video_, /*video=*/true, /*audio=*/false, /*events=*/false);
        } else if (!isAudio && !hello_audio_body_.empty()) {
            hello_audio_ = makeControl(static_cast<uint8_t>(ss::MessageType::Hello),
                                       static_cast<uint8_t>(ss::StreamId::Audio),
                                       0, 0, 0, std::vector<uint8_t>(hello_audio_body_));
            enqueue(hello_audio_, /*video=*/false, /*audio=*/true, /*events=*/false);
        }
    }
}

void WorkerLink::setCaptureStream(int64_t stream_id) {
    capture_stream_.store(stream_id < 0 ? -1 : stream_id);
    capture_stream_set_.store(stream_id >= 0);
    other_stream_warned_.store(false);
}

bool WorkerLink::carriesCaptureStream(uint32_t stream_id) {
    int64_t carried = capture_stream_.load(std::memory_order_relaxed);
    if (carried < 0 && capture_stream_.compare_exchange_strong(carried, stream_id)) {
        std::cerr << "[WorkerLink] socket carries capture stream " << stream_id
                  << " (first seen)" << std::endl;
        return true;
    }
    if (carried == static_cast<int64_t>(stream_id)) return true;
    if (!other_stream_warned_.exchange(true)) {
        // Once per pipeline start: the frame path calls this for every frame.
        std::cerr << "[WorkerLink] WARN: capture stream " << stream_id
                  << " goes to pipeline stages only; the socket carries stream "
                  << carried
                  << (capture_stream_set_.load() ? " (worker_stream)"
                                                 : " (first seen; set worker_stream on the input node to choose)")
                  << std::endl;
    }
    return false;
}

void WorkerLink::sendMedia(uint32_t stream, bool keyframe, int64_t pts_us,
                           std::shared_ptr<const std::vector<uint8_t>> payload) {
    if (!running_.load() || !payload || payload->empty()) return;
    const uint8_t wstream = wire_stream(stream);
    const bool is_video = (wstream == static_cast<uint8_t>(ss::StreamId::Video));
    const bool video_keyframe = keyframe && is_video;
    const uint8_t flags = video_keyframe ? ss::kFlagKeyframe : 0;

    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t seq = sequence_[wstream]++;  // per-stream counter; gaps => drops

    // Cache the keyframe for fast-start of late joiners (same refcounted buffer).
    if (video_keyframe) {
        keyframe_ = makeMedia(static_cast<uint8_t>(ss::MessageType::Keyframe),
                              wstream, flags, seq, pts_us, payload);
    }
    if (clients_.empty()) return;  // sequence still advanced + keyframe cached

    MessagePtr msg = makeMedia(static_cast<uint8_t>(ss::MessageType::Media),
                               wstream, flags, seq, pts_us, std::move(payload));
    enqueue(msg, /*video=*/is_video, /*audio=*/!is_video, /*events=*/false);
}

} // namespace zm
