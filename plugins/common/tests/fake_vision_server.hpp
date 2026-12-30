#pragma once
// fake_vision_server.hpp: an HTTP server on 127.0.0.1 that answers as its Script
// says and keeps every request (POSIX only).

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class FakeVisionServer {
public:
    struct Script {
        int status = 200;
        std::string body{};
        std::string headers{}; // extra lines, each ending in \r\n
        bool stall = false;    // take the request and never answer
    };
    struct Seen {
        std::string head;      // request line and headers
        nlohmann::json body;
    };

    // The last script is used for every later request.
    explicit FakeVisionServer(std::vector<Script> scripts) : scripts_(std::move(scripts)) {
        listen_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        ::listen(listen_, 8);
        socklen_t len = sizeof(a);
        ::getsockname(listen_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        thread_ = std::thread([this] { serve(); });
    }
    ~FakeVisionServer() {
        stop_ = true;
        thread_.join();
        ::close(listen_);
    }
    std::string url(const std::string& path = "/v1/chat/completions") const {
        return "http://127.0.0.1:" + std::to_string(port_) + path;
    }
    std::vector<Seen> seen() const {
        std::lock_guard<std::mutex> lk(m_);
        return seen_;
    }
    bool wait_for_requests(size_t n, int ms = 5000) const {
        for (; ms > 0; ms -= 10) {
            if (seen().size() >= n) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }

    // The answer `text` as each company sends it.
    static std::string openai(const std::string& text) {
        return nlohmann::json{{"choices", {{{"finish_reason", "stop"}, {"message", {{"content", text}}}}}}}.dump();
    }
    static std::string anthropic(const std::string& text) {
        return nlohmann::json{{"stop_reason", "end_turn"}, {"content", {{{"type", "text"}, {"text", text}}}}}.dump();
    }
    static std::string gemini(const std::string& text) {
        return nlohmann::json{
            {"status", "completed"},
            {"steps", {{{"type", "model_output"}, {"content", {{{"type", "text"}, {"text", text}}}}}}}}.dump();
    }

private:
    void serve() {
        while (!stop_) {
            pollfd p{listen_, POLLIN, 0};
            if (::poll(&p, 1, 20) <= 0) continue;
            const int fd = ::accept(listen_, nullptr, nullptr);
            if (fd < 0) continue;
            client(fd);
            ::close(fd);
        }
    }

    // False when the peer has gone or the test is over.
    bool read_more(int fd, std::string& in) {
        while (!stop_) {
            pollfd p{fd, POLLIN, 0};
            if (::poll(&p, 1, 20) <= 0) continue;
            char buf[65536];
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) return false;
            in.append(buf, static_cast<size_t>(n));
            return true;
        }
        return false;
    }

    void client(int fd) {
        std::string in;
        size_t end;
        while ((end = in.find("\r\n\r\n")) == std::string::npos)
            if (!read_more(fd, in)) return;
        const std::string head = in.substr(0, end + 2);
        const size_t at = head.find("Content-Length: ");
        const size_t length = at == std::string::npos ? 0 : std::stoul(head.substr(at + 16));
        while (in.size() < end + 4 + length)
            if (!read_more(fd, in)) return;
        Script s;
        {
            std::lock_guard<std::mutex> lk(m_);
            s = scripts_[std::min(seen_.size(), scripts_.size() - 1)];
            seen_.push_back({head, nlohmann::json::parse(in.substr(end + 4), nullptr, false)});
        }
        if (s.stall) {
            while (read_more(fd, in)) {}
            return;
        }
        const std::string out = "HTTP/1.1 " + std::to_string(s.status) + " X\r\nContent-Length: " +
                                std::to_string(s.body.size()) + "\r\nConnection: close\r\n" + s.headers + "\r\n" + s.body;
#ifdef MSG_NOSIGNAL
        const int flags = MSG_NOSIGNAL;
#else
        const int flags = 0;
#endif
        for (size_t sent = 0; sent < out.size();) {
            const ssize_t w = ::send(fd, out.data() + sent, out.size() - sent, flags);
            if (w <= 0) return;
            sent += static_cast<size_t>(w);
        }
    }

    std::vector<Script> scripts_;
    std::vector<Seen> seen_;
    mutable std::mutex m_;
    std::atomic<bool> stop_{false};
    int listen_ = -1;
    int port_ = 0;
    std::thread thread_;
};
