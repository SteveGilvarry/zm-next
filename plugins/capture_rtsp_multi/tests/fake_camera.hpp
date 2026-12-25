#pragma once
// fake_camera.hpp - a one-client-at-a-time RTSP server on 127.0.0.1 that sends a
// short MPEG-4 clip over the RTSP connection (POSIX only). Each connection does
// what its Script says, so a test can drop, freeze or refuse the camera.
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
}

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

class FakeCamera {
public:
    enum class Then { Close, Freeze };
    struct Script {
        bool answer = true;   // false: accept the connection and never say a word
        int frames = 1 << 30;
        Then then = Then::Close;
        int wait_ms = 0;      // before answering, as a camera that is starting up
    };

    // The last script is used for every later connection.
    explicit FakeCamera(std::vector<Script> scripts) : scripts_(std::move(scripts)) {
        encode();
        listen_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        ::listen(listen_, 4);
        socklen_t len = sizeof(a);
        ::getsockname(listen_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        thread_ = std::thread([this] { serve(); });
    }
    ~FakeCamera() {
        stop_ = true;
        thread_.join();
        ::close(listen_);
    }
    std::string url() const { return "rtsp://127.0.0.1:" + std::to_string(port_) + "/live"; }
    int connections() const { return connections_; }
    int teardowns() const { return teardowns_; }
    // The first picture of every connection, a keyframe.
    const std::vector<uint8_t>& first_frame() const { return frames_[0]; }

private:
    void encode() {
        const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
        AVCodecContext* c = avcodec_alloc_context3(codec);
        c->width = 96;
        c->height = 64;
        c->pix_fmt = AV_PIX_FMT_YUV420P;
        c->time_base = {1, 25};
        c->framerate = {25, 1};
        c->gop_size = 12;
        c->max_b_frames = 0;
        c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        avcodec_open2(c, codec, nullptr);
        static const char* hex = "0123456789abcdef";
        for (int i = 0; i < c->extradata_size; ++i) {
            config_ += hex[c->extradata[i] >> 4];
            config_ += hex[c->extradata[i] & 15];
        }
        AVFrame* f = av_frame_alloc();
        f->width = c->width;
        f->height = c->height;
        f->format = c->pix_fmt;
        av_frame_get_buffer(f, 0);
        AVPacket* p = av_packet_alloc();
        for (int n = 0; n < 48; ++n) {
            av_frame_make_writable(f);
            std::memset(f->data[0], 40 + n, static_cast<size_t>(f->linesize[0]) * 64);
            std::memset(f->data[1], 128, static_cast<size_t>(f->linesize[1]) * 32);
            std::memset(f->data[2], 128, static_cast<size_t>(f->linesize[2]) * 32);
            f->pts = n;
            avcodec_send_frame(c, f);
            while (avcodec_receive_packet(c, p) == 0) {
                frames_.emplace_back(p->data, p->data + p->size);
                av_packet_unref(p);
            }
        }
        av_packet_free(&p);
        av_frame_free(&f);
        avcodec_free_context(&c);
    }

    void serve() {
        while (!stop_) {
            pollfd p{listen_, POLLIN, 0};
            if (::poll(&p, 1, 20) <= 0) continue;
            const int fd = ::accept(listen_, nullptr, nullptr);
            if (fd < 0) continue;
            const size_t n = static_cast<size_t>(connections_++);
            client(fd, scripts_[std::min(n, scripts_.size() - 1)]);
            ::close(fd);
        }
    }

    // False once the peer has gone.
    bool send_all(int fd, const std::string& s) {
#ifdef MSG_NOSIGNAL
        const int flags = MSG_NOSIGNAL;
#else
        const int flags = 0;
#endif
        for (size_t at = 0; at < s.size();) {
            const ssize_t w = ::send(fd, s.data() + at, s.size() - at, flags);
            if (w <= 0) return false;
            at += static_cast<size_t>(w);
        }
        return true;
    }

    // Answers what has arrived within `ms`. False once the peer has gone.
    bool requests(int fd, int ms, bool answer, std::string& in, bool& playing) {
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, ms) <= 0) return true;
        char buf[4096];
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        in.append(buf, static_cast<size_t>(n));
        // Skip interleaved RTCP reports.
        while (in.size() >= 4 && in[0] == '$') {
            const size_t len = 4 + (static_cast<uint8_t>(in[2]) << 8 | static_cast<uint8_t>(in[3]));
            if (in.size() < len) return true;
            in.erase(0, len);
        }
        for (size_t end; (end = in.find("\r\n\r\n")) != std::string::npos;) {
            const std::string req = in.substr(0, end);
            in.erase(0, end + 4);
            if (req.rfind("TEARDOWN", 0) == 0) { ++teardowns_; return false; }
            if (!answer) continue;
            const size_t c = req.find("CSeq: ");
            std::string r = "RTSP/1.0 200 OK\r\nCSeq: " + req.substr(c + 6, req.find("\r\n", c) - c - 6) + "\r\n";
            std::string body;
            if (req.rfind("OPTIONS", 0) == 0) {
                r += "Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN\r\n";
            } else if (req.rfind("DESCRIBE", 0) == 0) {
                body = "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=cam\r\nt=0 0\r\nm=video 0 RTP/AVP 96\r\n"
                       "a=rtpmap:96 MP4V-ES/90000\r\na=framerate:25\r\na=fmtp:96 profile-level-id=1; config=" +
                       config_ + "\r\na=control:track0\r\n";
                r += "Content-Type: application/sdp\r\n";
            } else if (req.rfind("SETUP", 0) == 0) {
                r += "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\nSession: 1\r\n";
            } else if (req.rfind("PLAY", 0) == 0) {
                r += "Session: 1\r\n";
                playing = true;
            }
            r += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
            if (!send_all(fd, r)) return false;
        }
        return true;
    }

    void client(int fd, const Script& script) {
#ifdef SO_NOSIGPIPE
        int on = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
        std::string in;
        bool playing = false;
        // By the clock: on a busy Mac each short sleep can take many times its length.
        const auto answer_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(script.wait_ms);
        while (!stop_ && std::chrono::steady_clock::now() < answer_at)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        while (!playing)
            if (stop_ || !requests(fd, 20, script.answer, in, playing)) return;
        uint16_t seq = 0;
        for (int n = 0; n < script.frames; ++n) {
            const auto& f = frames_[static_cast<size_t>(n) % frames_.size()];
            for (size_t at = 0; at < f.size(); at += 1200) {
                const size_t len = std::min<size_t>(1200, f.size() - at);
                const uint32_t ts = static_cast<uint32_t>(n) * 3600;
                const size_t rtp = 12 + len;
                std::string pkt = {'$', 0, static_cast<char>(rtp >> 8), static_cast<char>(rtp),
                                   static_cast<char>(0x80),
                                   static_cast<char>((at + len == f.size() ? 0x80 : 0) | 96),
                                   static_cast<char>(seq >> 8), static_cast<char>(seq),
                                   static_cast<char>(ts >> 24), static_cast<char>(ts >> 16),
                                   static_cast<char>(ts >> 8), static_cast<char>(ts), 0, 0, 0, 1};
                ++seq;
                pkt.append(reinterpret_cast<const char*>(f.data() + at), len);
                if (!send_all(fd, pkt)) return;
            }
            // Five times faster than life, so the tests are short.
            if (stop_ || !requests(fd, 8, true, in, playing)) return;
        }
        if (script.then == Then::Close) return;
        while (!stop_ && requests(fd, 20, false, in, playing)) {}
    }

    std::vector<Script> scripts_;
    std::vector<std::vector<uint8_t>> frames_;
    std::string config_;
    int listen_ = -1;
    int port_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<int> connections_{0};
    std::atomic<int> teardowns_{0};
    std::thread thread_;
};
