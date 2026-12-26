// wl_dump: connect to a zm-core worker socket as a canonical consumer and print
// every framed message (Hello / Media / Keyframe / Stats / Event / Bye). A live
// end-to-end probe for the per-monitor worker interface, speaking the same wire
// protocol as the ZoneMinder zmc producer and the zm-api consumer.
// Usage: wl_dump <socket> [seconds] [command-json]
//   With command-json (e.g. '{"cmd":"snapshot_now","request_id":1}') the tool
//   sends it as a Command right after connecting and prints the Response. Events
//   answering a command (they carry "request_id") are printed at more length.

#include "zm/net_compat.hpp"   // winsock2 first on Windows; POSIX sockets elsewhere
#include "zm/stream_socket_protocol.hpp"

#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>
#include <iostream>
#include <thread>
#include <chrono>

namespace ss = zm::stream_socket;

int main(int argc, char** argv) {
    // Line-buffer stdout so each printed frame/event is emitted immediately when
    // piped (not held in a block buffer and flushed in bursts) — keeps a live feed
    // through `wl_dump | grep ...` real-time.
#ifdef _WIN32
    // MSVC has no line buffering (_IOLBF means _IOFBF) and rejects size 0 with an
    // invalid-parameter assert, so go unbuffered.
    setvbuf(stdout, nullptr, _IONBF, 0);
#else
    setvbuf(stdout, nullptr, _IOLBF, 0);
#endif
    if (argc < 2) { std::cerr << "usage: wl_dump <socket> [seconds] [command-json]\n"; return 2; }
    const std::string path = argv[1];
    const int seconds = argc > 2 ? atoi(argv[2]) : 5;
    const std::string command = argc > 3 ? argv[3] : "";

    zm_net_init();   // WSAStartup on Windows; no-op on POSIX
    int fd = static_cast<int>(::socket(AF_UNIX, SOCK_STREAM, 0));
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    for (int i = 0; i < 200; ++i) {
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (i == 199) { std::cerr << "could not connect to " << path << "\n"; return 1; }
    }
    std::cout << "connected to " << path << "\n";
    // No Subscribe needed: a canonical consumer receives everything by default.

    if (!command.empty()) {
        ss::Header ch{};
        ch.length = ss::kHeaderLengthBytes + static_cast<uint32_t>(command.size());
        ch.version = ss::kProtocolVersion;
        ch.type = static_cast<uint8_t>(ss::MessageType::Command);
        ch.stream = static_cast<uint8_t>(ss::StreamId::Monitor);
        uint8_t hb[ss::kHeaderSize];
        ss::SerializeHeader(ch, hb);
        std::string frame(reinterpret_cast<const char*>(hb), ss::kHeaderSize);
        frame += command;
        if (zm_writefd(fd, frame.data(), frame.size()) != static_cast<ssize_t>(frame.size())) {
            std::cerr << "failed to send command\n";
            return 1;
        }
        // A configure carries secrets: name it without echoing the body.
        if (command.find("\"secrets\"") != std::string::npos)
            std::cout << "COMMAND sent (" << command.size() << " bytes, contains secrets)\n";
        else
            std::cout << "COMMAND sent " << command << "\n";
    }

    std::string buf;
    int hello = 0, media = 0, keyframe = 0, events = 0, stats = 0, bye = 0, other = 0;
    long mediaBytes = 0;
    time_t end = time(nullptr) + seconds;
    while (time(nullptr) < end) {
        pollfd pfd{};
        pfd.fd = static_cast<decltype(pfd.fd)>(fd);
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (zm_poll(&pfd, 1, 200) <= 0) continue;
        char tmp[65536];
        ssize_t n = zm_readfd(fd, tmp, sizeof(tmp));
        if (n <= 0) break;
        buf.append(tmp, n);
        while (buf.size() >= ss::kHeaderSize) {
            const uint8_t* p = reinterpret_cast<const uint8_t*>(buf.data());
            ss::Header h{};
            if (!ss::ParseHeader(p, h)) { std::cout << "BAD HEADER, resync\n"; buf.clear(); break; }
            const size_t payload_len = h.payload_size();
            if (buf.size() < ss::kHeaderSize + payload_len) break;
            const uint8_t* body = p + ss::kHeaderSize;

            switch (static_cast<ss::MessageType>(h.type)) {
                case ss::MessageType::Hello: {
                    ++hello;
                    ss::HelloInfo info;
                    if (ss::ParseHello(body, payload_len, info))
                        std::cout << "HELLO stream=" << int(h.stream)
                                  << " codec_id=" << info.codec_id
                                  << " " << info.width << "x" << info.height
                                  << " sr=" << info.sample_rate
                                  << " extradata=" << info.extradata.size()
                                  << " gen=" << h.generation << "\n";
                    else
                        std::cout << "HELLO (unparsable, " << payload_len << " bytes)\n";
                    break;
                }
                case ss::MessageType::Media:
                    ++media; mediaBytes += payload_len;
                    if (media <= 3 || media % 25 == 0)
                        std::cout << "MEDIA #" << media << " stream=" << int(h.stream)
                                  << " key=" << ((h.flags & ss::kFlagKeyframe) ? 1 : 0)
                                  << " seq=" << h.sequence << " pts=" << h.pts_us
                                  << " bytes=" << payload_len << "\n";
                    break;
                case ss::MessageType::Keyframe:
                    ++keyframe;
                    std::cout << "KEYFRAME stream=" << int(h.stream)
                              << " pts=" << h.pts_us << " bytes=" << payload_len << "\n";
                    break;
                case ss::MessageType::Stats: {
                    ++stats;
                    uint64_t sent = 0, dropped = 0;
                    ss::ParseStats(body, payload_len, sent, dropped);
                    std::cout << "STATS sent=" << sent << " dropped=" << dropped;
                    double capture = 0, analysis = 0;
                    if (ss::ParseStatsRates(body, payload_len, capture, analysis))
                        std::cout << " capture_fps=" << capture << " analysis_fps=" << analysis;
                    std::cout << "\n";
                    break;
                }
                case ss::MessageType::Event: {
                    ++events;
                    ss::MonitorEvent ev;
                    if (ss::ParseEvent(body, payload_len, ev)) {
                        std::cout << "EVENT code=0x" << std::hex << ev.code << std::dec;
                        // WL_DUMP_FULL=1 prints whole events (detections, alerts).
                        static const bool full = std::getenv("WL_DUMP_FULL") != nullptr;
                        if (!ev.json_detail.empty())
                            std::cout << " detail=" << (full ? ev.json_detail : ev.json_detail.substr(
                                0, ev.json_detail.find("\"request_id\"") != std::string::npos ? 600 : 160));
                        else if (!ev.message.empty())
                            std::cout << " msg=" << (full ? ev.message : ev.message.substr(0, 120));
                        std::cout << "\n";
                    } else {
                        std::cout << "EVENT (unparsable, " << payload_len << " bytes)\n";
                    }
                    break;
                }
                case ss::MessageType::Bye:
                    ++bye;
                    std::cout << "BYE\n";
                    break;
                case ss::MessageType::WorkerHello:
                    std::cout << "WORKER_HELLO " << std::string(reinterpret_cast<const char*>(body), payload_len) << "\n";
                    break;
                case ss::MessageType::Response:
                    std::cout << "RESPONSE " << std::string(reinterpret_cast<const char*>(body), payload_len) << "\n";
                    break;
                default:
                    ++other;
                    break;
            }
            buf.erase(0, ss::kHeaderSize + payload_len);
        }
    }
    std::cout << "--- summary: hello=" << hello << " media=" << media
              << " (" << mediaBytes << " bytes) keyframe=" << keyframe
              << " events=" << events << " stats=" << stats
              << " bye=" << bye << " other=" << other << " ---\n";
    zm_closefd(fd);
    return 0;
}
