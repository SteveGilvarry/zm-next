// net_compat.hpp pulls in <winsock2.h> first on Windows (before any <windows.h>).
#include "zm/net_compat.hpp"

#include "zm/StageRunner.hpp"
#include "zm/WorkerLink.hpp"
#include "zm/stream_socket_protocol.hpp"
#include "zm/EventBus.hpp"
#if defined(_WIN32)
#include "zm/win_identity.hpp"
#endif

#include <nlohmann/json.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <functional>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <thread>
#include <chrono>
#include <cstdint>
#include <cstdlib>

namespace ss = zm::stream_socket;
using json = nlohmann::json;

namespace {

// A link config under which this test process is only an observer: the control
// list names someone else (a uid on POSIX, LocalSystem's SID on Windows; each
// platform ignores the other field).
zm::WorkerLink::Config observer_config() {
    zm::WorkerLink::Config cfg;
    cfg.control_uids = {zm_own_uid() + 4242};
    cfg.control_sids = {"S-1-5-18"};
    return cfg;
}

int connect_client(const std::string& path) {
    zm_net_init();
    int fd = static_cast<int>(::socket(AF_UNIX, SOCK_STREAM, 0));
    EXPECT_GE(fd, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    for (int i = 0; i < 100; ++i) {
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0)
            return fd;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ADD_FAILURE() << "could not connect to " << path;
    zm_closefd(fd);
    return -1;
}

bool wait_readable(int fd, int timeout_ms) {
    pollfd p{};
    p.fd = static_cast<decltype(p.fd)>(fd);
    p.events = POLLIN;
    p.revents = 0;
    return zm_poll(&p, 1, timeout_ms) > 0 && (p.revents & POLLIN);
}

bool read_n(int fd, void* buf, size_t n) {
    size_t off = 0;
    auto* p = static_cast<uint8_t*>(buf);
    while (off < n) {
        ssize_t r = zm_readfd(fd, p + off, n - off);
        if (r <= 0) return false;
        off += static_cast<size_t>(r);
    }
    return true;
}

// Read one canonical wire unit: a 24-byte header followed by payload_size bytes.
bool read_msg(int fd, ss::Header& h, std::vector<uint8_t>* payload = nullptr) {
    uint8_t hdr[ss::kHeaderSize];
    if (!read_n(fd, hdr, ss::kHeaderSize)) return false;
    if (!ss::ParseHeader(hdr, h)) return false;
    const size_t plen = h.payload_size();
    std::vector<uint8_t> body(plen);
    if (plen && !read_n(fd, body.data(), plen)) return false;
    if (payload) *payload = std::move(body);
    return true;
}

void write_msg(int fd, ss::MessageType type, ss::StreamId stream, int64_t pts,
               const std::string& body) {
    ss::Header h{};
    h.length = ss::kHeaderLengthBytes + static_cast<uint32_t>(body.size());
    h.version = ss::kProtocolVersion;
    h.type = static_cast<uint8_t>(type);
    h.stream = static_cast<uint8_t>(stream);
    h.flags = 0;
    h.sequence = 0;
    h.generation = 0;
    h.pts_us = static_cast<uint64_t>(pts);
    uint8_t hb[ss::kHeaderSize];
    ss::SerializeHeader(h, hb);
    ASSERT_EQ(zm_writefd(fd, hb, ss::kHeaderSize), static_cast<ssize_t>(ss::kHeaderSize));
    if (!body.empty())
        ASSERT_EQ(zm_writefd(fd, body.data(), body.size()), static_cast<ssize_t>(body.size()));
}

void send_subscribe(int fd, bool video, bool audio = false, bool events = true) {
    json s = {{"video", video}, {"audio", audio}, {"events", events}};
    write_msg(fd, ss::MessageType::Subscribe, ss::StreamId::Monitor, 0, s.dump());
}

// AF_UNIX socket directory: Windows has no /tmp, so use %TEMP%.
inline std::string sock_dir() {
#if defined(_WIN32)
    const char* t = std::getenv("TEMP");
    return std::string(t ? t : ".") + "\\";
#else
    return "/tmp/";
#endif
}

std::string temp_socket_path(int n = -1) {
    std::string p = sock_dir() + "zm_wl_test_" + std::to_string(zm_getpid());
    if (n >= 0) p += "_" + std::to_string(n);
    return p + ".sock";
}

// connect() returns once the kernel queues the connection, before WorkerLink's
// loop has accepted and registered the client; a live event published in that
// gap has no subscriber. A Command always gets a Response, so waiting for one
// proves the client is registered. Other queued frames (snapshot, Hello) are
// skipped and not needed by callers.
bool wait_registered(int fd) {
    const std::string ping = R"({"name":"__ping__","request_id":424242})";
    ss::Header h{};
    h.length = ss::kHeaderLengthBytes + static_cast<uint32_t>(ping.size());
    h.version = ss::kProtocolVersion;
    h.type = static_cast<uint8_t>(ss::MessageType::Command);
    h.stream = static_cast<uint8_t>(ss::StreamId::Monitor);
    uint8_t hb[ss::kHeaderSize];
    ss::SerializeHeader(h, hb);
    if (zm_writefd(fd, hb, ss::kHeaderSize) != static_cast<ssize_t>(ss::kHeaderSize)) return false;
    if (zm_writefd(fd, ping.data(), ping.size()) != static_cast<ssize_t>(ping.size())) return false;
    for (int i = 0; i < 20; ++i) {
        if (!wait_readable(fd, 2000)) return false;
        ss::Header rh;
        if (!read_msg(fd, rh)) return false;
        if (rh.type == static_cast<uint8_t>(ss::MessageType::Response)) return true;
    }
    return false;
}

} // namespace

TEST(WorkerLinkTest, SnapshotOnConnectThenEvent) {
    const std::string path = temp_socket_path();
    zm::WorkerLink link(/*monitor_id=*/7, path);
    link.setSnapshotJson(R"({"type":"state_changed","state":"IDLE"})");
    ASSERT_TRUE(link.start());

    int client = connect_client(path);
    ASSERT_GE(client, 0);

    // The snapshot is replayed to every consumer on connect.
    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Event));
    ss::MonitorEvent ev;
    ASSERT_TRUE(ss::ParseEvent(body.data(), body.size(), ev));
    EXPECT_EQ(ev.code, ss::kEventSnapshot);

    // A subsequently published motion event maps to a DETECTION event frame.
    link.publishEventJson(R"({"type":"motion","pixels":1234})");
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Event));
    ASSERT_TRUE(ss::ParseEvent(body.data(), body.size(), ev));
    EXPECT_EQ(ev.code, ss::kEventDetection);
    EXPECT_NE(ev.json_detail.find("1234"), std::string::npos);

    zm_closefd(client);
    link.stop();
}

TEST(WorkerLinkTest, CommandRequestResponse) {
    const std::string path = temp_socket_path();
    zm::WorkerLink link(/*monitor_id=*/1, path);
    link.setCommandHandler([](const std::string& name, const std::string& args) {
        zm::WorkerLink::CommandResult r;
        if (name == "status") { r.ok = true; r.message = "ok"; r.data_json = R"({"plugins":3})"; }
        else { r.ok = false; r.message = "unknown_command"; }
        (void)args;
        return r;
    });
    ASSERT_TRUE(link.start());

    int client = connect_client(path);
    ASSERT_GE(client, 0);

    json cmd = {{"request_id", 42}, {"name", "status"}};
    write_msg(client, ss::MessageType::Command, ss::StreamId::Monitor, 0, cmd.dump());

    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Response));
    json resp = json::parse(body.begin(), body.end());
    EXPECT_EQ(resp["request_id"], 42u);
    EXPECT_TRUE(resp["ok"]);
    EXPECT_NE(resp["data"].get<std::string>().find("3"), std::string::npos);

    zm_closefd(client);
    link.stop();
}

TEST(WorkerLinkTest, EventsOnlyConsumerGetsNoMedia) {
    const std::string path = temp_socket_path();
    zm::WorkerLink link(/*monitor_id=*/2, path);
    ASSERT_TRUE(link.start());

    int client = connect_client(path);
    ASSERT_GE(client, 0);

    // Subscribe to events only (record-only / no-view consumer).
    send_subscribe(client, /*video=*/false, /*audio=*/false, /*events=*/true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // Media must NOT reach an events-only consumer...
    auto payload = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t>{1, 2, 3, 4});
    link.sendMedia(/*stream=*/1, /*keyframe=*/true, /*pts=*/100, payload);
    // ...but an event must.
    link.publishEventJson(R"({"type":"capture_failed"})");

    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Event));
    ss::MonitorEvent ev;
    ASSERT_TRUE(ss::ParseEvent(body.data(), body.size(), ev));
    EXPECT_EQ(ev.code, ss::kEventCaptureFailed);

    zm_closefd(client);
    link.stop();
}

TEST(WorkerLinkTest, VideoSubscriberReceivesMediaPayload) {
    const std::string path = temp_socket_path();
    zm::WorkerLink link(/*monitor_id=*/3, path);
    ASSERT_TRUE(link.start());

    int client = connect_client(path);
    ASSERT_GE(client, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    std::vector<uint8_t> au{0, 0, 0, 1, 9, 8, 7, 6, 5};  // pretend access unit
    auto payload = std::make_shared<std::vector<uint8_t>>(au);
    link.sendMedia(/*stream=*/1, /*keyframe=*/true, /*pts=*/4242, payload);

    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Media));
    EXPECT_EQ(h.stream, static_cast<uint8_t>(ss::StreamId::Video));
    EXPECT_TRUE(h.flags & ss::kFlagKeyframe);
    EXPECT_EQ(h.pts_us, 4242u);
    EXPECT_EQ(body, au);  // payload arrived intact

    zm_closefd(client);
    link.stop();
}

// zm-api keeps an events-only connection and turns video on for a viewer, who
// should not have to wait for the camera's next keyframe.
TEST(WorkerLinkTest, TurningVideoOnReplaysTheLastKeyframe) {
    const std::string path = temp_socket_path();
    zm::WorkerLink link(/*monitor_id=*/3, path);
    ASSERT_TRUE(link.start());
    const int client = connect_client(path);
    ASSERT_GE(client, 0);
    send_subscribe(client, /*video=*/false);
    ASSERT_TRUE(wait_registered(client));

    const std::vector<uint8_t> key{0, 0, 0, 1, 0x65, 1, 2, 3};
    link.sendMedia(/*stream=*/1, /*keyframe=*/true, /*pts=*/100, std::make_shared<std::vector<uint8_t>>(key));
    send_subscribe(client, /*video=*/true);
    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.pts_us, 100u);
    EXPECT_EQ(body, key);

    // Asking again for what it already gets must not send it twice.
    send_subscribe(client, /*video=*/true);
    link.publishEventJson(R"({"type":"capture_failed"})");
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Event));
    zm_closefd(client);
    link.stop();
}

TEST(WorkerLinkTest, StreamMetadataBecomesHello) {
    const std::string path = temp_socket_path();
    zm::WorkerLink link(/*monitor_id=*/4, path);
    ASSERT_TRUE(link.start());

    int client = connect_client(path);
    ASSERT_GE(client, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // "AAECAw==" is base64 for bytes {0,1,2,3} (stand-in for SPS/PPS extradata).
    link.publishEventJson(
        R"({"event":"StreamMetadata","stream_id":0,"codec_id":27,"width":1920,)"
        R"("height":1080,"pix_fmt":0,"profile":100,"level":40,"extradata":"AAECAw=="})");

    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Hello));
    ss::HelloInfo info;
    ASSERT_TRUE(ss::ParseHello(body.data(), body.size(), info));
    EXPECT_EQ(info.codec_id, 27u);
    EXPECT_EQ(info.width, 1920u);
    EXPECT_EQ(info.height, 1080u);
    ASSERT_EQ(info.extradata.size(), 4u);
    EXPECT_EQ(info.extradata[3], 3);

    zm_closefd(client);
    link.stop();
}

// One capture plugin can emit several streams (main + sub), but the socket has
// one video stream. Only the chosen capture stream may claim it; without a choice
// the first stream seen does.
TEST(WorkerLinkTest, CarriesOneCaptureStream) {
    zm::WorkerLink link(/*monitor_id=*/22, temp_socket_path(22));
    EXPECT_TRUE(link.carriesCaptureStream(3));   // unset: first seen claims it
    EXPECT_TRUE(link.carriesCaptureStream(3));
    EXPECT_FALSE(link.carriesCaptureStream(0));
    link.setCaptureStream(0);                    // a new pipeline resets the claim
    EXPECT_TRUE(link.carriesCaptureStream(0));
    EXPECT_FALSE(link.carriesCaptureStream(3));
    link.setCaptureStream(-1);
    EXPECT_TRUE(link.carriesCaptureStream(5));
    EXPECT_FALSE(link.carriesCaptureStream(0));
}

// An encoder's output_stream_id: live view gets its picture and, with output_audio, its sound.
TEST(WorkerLinkTest, StageSendsPictureAndSound) {
    const std::string path = temp_socket_path(23);
    zm::WorkerLink link(/*monitor_id=*/23, path);
    link.setCaptureStream(100);
    ASSERT_TRUE(link.start());
    const int client = connect_client(path);
    ASSERT_GE(client, 0);
    ASSERT_TRUE(wait_registered(client));

    zm_plugin_t plugin{};
    zm::StageRunner stage(&plugin, 4);
    stage.setLink(&link, 100);
    const auto send = [&](uint32_t kind, uint32_t stream, uint64_t pts) {
        std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + 3, 7);
        zm_frame_hdr_t h{};
        h.stream_id = stream;
        h.hw_type = kind;
        h.bytes = 3;
        h.pts_usec = pts;
        std::memcpy(buf.data(), &h, sizeof(h));
        stage.forwardToChildren(buf.data(), buf.size());
    };
    send(ZM_FRAME_COMPRESSED_AUDIO, 0, 1);   // the camera's own, not on this socket
    send(ZM_FRAME_COMPRESSED, 100, 2);
    send(ZM_FRAME_COMPRESSED_AUDIO, 100, 3);

    ss::Header h;
    ASSERT_TRUE(read_msg(client, h, nullptr));
    EXPECT_EQ(h.stream, static_cast<uint8_t>(ss::StreamId::Video));
    EXPECT_EQ(h.pts_us, 2u);
    ASSERT_TRUE(read_msg(client, h, nullptr));
    EXPECT_EQ(h.stream, static_cast<uint8_t>(ss::StreamId::Audio));
    EXPECT_EQ(h.pts_us, 3u);
    zm_closefd(client);
    link.stop();
}

// Another capture stream's StreamMetadata must not replace the socket's HELLO
// (it used to, bumping the generation on every camera that connected).
TEST(WorkerLinkTest, OtherCaptureStreamMetadataIgnored) {
    const std::string path = temp_socket_path(23);
    zm::WorkerLink link(/*monitor_id=*/23, path);
    link.setCaptureStream(1);
    ASSERT_TRUE(link.start());
    link.publishEventJson(R"({"event":"StreamMetadata","stream_id":1,"codec_id":27,"width":1280,"height":720})");
    link.publishEventJson(R"({"event":"StreamMetadata","stream_id":0,"codec_id":27,"width":640,"height":360})");
    link.publishEventJson(R"({"event":"StreamMetadata","stream_id":2,"codec_id":173,"width":352,"height":288})");

    int client = connect_client(path);
    ASSERT_GE(client, 0);
    ss::Header h;
    std::vector<uint8_t> body;
    bool gotHello = false;
    while (!gotHello && wait_readable(client, 2000) && read_msg(client, h, &body))
        gotHello = (h.type == static_cast<uint8_t>(ss::MessageType::Hello));
    ASSERT_TRUE(gotHello);
    ss::HelloInfo info;
    ASSERT_TRUE(ss::ParseHello(body.data(), body.size(), info));
    EXPECT_EQ(info.width, 1280u);
    EXPECT_EQ(info.codec_id, 27u);
    EXPECT_EQ(h.generation, 0u);  // no reconfigure from the other streams

    zm_closefd(client);
    link.stop();
}

// A consumer that connects AFTER stream params were established must still get a
// Hello on connect (cached + replayed), so it can initialize its decoder without
// waiting for the next generation bump.
TEST(WorkerLinkTest, HelloReplayedToLateConsumer) {
    const std::string path = temp_socket_path(900);
    zm::WorkerLink link(/*monitor_id=*/9, path);
    ASSERT_TRUE(link.start());

    // Stream params arrive BEFORE any consumer connects.
    link.publishEventJson(
        R"({"event":"StreamMetadata","stream_id":0,"codec_id":27,"width":1280,)"
        R"("height":720,"pix_fmt":0,"profile":100,"level":40,"extradata":"AAECAw=="})");
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    int client = connect_client(path);
    ASSERT_GE(client, 0);

    // The very first frame the late consumer receives must be the replayed Hello.
    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Hello));
    ss::HelloInfo info;
    ASSERT_TRUE(ss::ParseHello(body.data(), body.size(), info));
    EXPECT_EQ(info.codec_id, 27u);
    EXPECT_EQ(info.width, 1280u);

    zm_closefd(client);
    link.stop();
}

// A consumer that disconnects and reconnects must get the Hello again.
TEST(WorkerLinkTest, ReconnectReceivesHelloAgain) {
    const std::string path = temp_socket_path(960);
    zm::WorkerLink link(/*monitor_id=*/12, path);
    ASSERT_TRUE(link.start());
    link.publishEventJson(
        R"({"event":"StreamMetadata","stream_id":0,"codec_id":27,"width":800,)"
        R"("height":600,"pix_fmt":0,"profile":100,"level":40,"extradata":"AAECAw=="})");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    for (int attempt = 0; attempt < 2; ++attempt) {
        int client = connect_client(path);
        ASSERT_GE(client, 0) << "attempt " << attempt;
        ss::Header h;
        std::vector<uint8_t> body;
        ASSERT_TRUE(read_msg(client, h, &body)) << "attempt " << attempt;
        ASSERT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Hello)) << "attempt " << attempt;
        ss::HelloInfo info;
        ASSERT_TRUE(ss::ParseHello(body.data(), body.size(), info));
        EXPECT_EQ(info.width, 800u);
        zm_closefd(client);  // disconnect; the worker must reap us and serve the next
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    link.stop();
}

// Cold-start stress: repeatedly connect + stream, asserting the consumer always
// begins receiving media within a bounded window.
TEST(WorkerLinkTest, ColdStartAlwaysReceivesMedia) {
    const int kTrials = 25;
    for (int t = 0; t < kTrials; ++t) {
        const std::string path = temp_socket_path(1000 + t);
        zm::WorkerLink link(/*monitor_id=*/10, path);
        ASSERT_TRUE(link.start()) << "trial " << t;

        int client = connect_client(path);
        ASSERT_GE(client, 0) << "trial " << t;
        send_subscribe(client, /*video=*/true, /*audio=*/false, /*events=*/false);

        bool gotMedia = false;
        for (int i = 0; i < 200 && !gotMedia; ++i) {
            auto payload = std::make_shared<std::vector<uint8_t>>(
                std::vector<uint8_t>{0, 0, 0, 1, static_cast<uint8_t>(i)});
            link.sendMedia(/*stream=*/1, /*keyframe=*/i == 0, /*pts=*/i * 1000, payload);
            while (wait_readable(client, 5)) {
                ss::Header h;
                std::vector<uint8_t> body;
                if (!read_msg(client, h, &body)) { gotMedia = false; break; }
                if (h.type == static_cast<uint8_t>(ss::MessageType::Media)) { gotMedia = true; break; }
            }
        }
        EXPECT_TRUE(gotMedia) << "trial " << t << ": consumer never received media";

        zm_closefd(client);
        link.stop();
    }
}

// A health/lifecycle event published before a consumer connects must be replayed
// as that consumer's connect snapshot; detection events must NOT become it.
TEST(WorkerLinkTest, HealthEventRefreshesSnapshot) {
    const std::string path = temp_socket_path(950);
    zm::WorkerLink link(/*monitor_id=*/11, path);
    ASSERT_TRUE(link.start());

    // A detection arrives first (must NOT become the snapshot)...
    link.publishEventJson(R"({"type":"detection","detections":[]})");
    // ...then a health event (this IS current status).
    link.publishEventJson(R"({"type":"connection_failed","message":"dead input"})");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    int client = connect_client(path);
    ASSERT_GE(client, 0);
    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Event));
    ss::MonitorEvent ev;
    ASSERT_TRUE(ss::ParseEvent(body.data(), body.size(), ev));
    EXPECT_EQ(ev.code, ss::kEventConnectionFailed);
    EXPECT_NE(ev.message.find("dead input"), std::string::npos);

    zm_closefd(client);
    link.stop();
}

// A recording-saved (EventClip) event maps to the RECORDING_SAVED extension code
// and carries its metadata in the JSON detail TLV.
TEST(WorkerLinkTest, RecordingSavedEvent) {
    const std::string path = temp_socket_path(970);
    zm::WorkerLink link(/*monitor_id=*/13, path);
    ASSERT_TRUE(link.start());

    int client = connect_client(path);
    ASSERT_GE(client, 0);
    ASSERT_TRUE(wait_registered(client));

    link.publishEventJson(R"({"event":"EventClip","path":"/data/ev/1.mp4","duration":15})");

    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Event));
    ss::MonitorEvent ev;
    ASSERT_TRUE(ss::ParseEvent(body.data(), body.size(), ev));
    EXPECT_EQ(ev.code, ss::kEventRecordingSaved);
    EXPECT_NE(ev.json_detail.find("1.mp4"), std::string::npos);

    zm_closefd(client);
    link.stop();
}

// store_event's segment-open request maps to the recording_opening extension
// code (0x0304) and carries clip_token in the JSON detail TLV.
TEST(WorkerLinkTest, RecordingOpeningEvent) {
    const std::string path = temp_socket_path(980);
    zm::WorkerLink link(/*monitor_id=*/14, path);
    ASSERT_TRUE(link.start());

    int client = connect_client(path);
    ASSERT_GE(client, 0);
    ASSERT_TRUE(wait_registered(client));

    link.publishEventJson(
        R"({"event":"RecordingOpening","clip_token":"14-7-1","trigger":"detection"})");

    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Event));
    ss::MonitorEvent ev;
    ASSERT_TRUE(ss::ParseEvent(body.data(), body.size(), ev));
    EXPECT_EQ(ev.code, ss::kEventRecordingOpening);
    EXPECT_NE(ev.json_detail.find("14-7-1"), std::string::npos);
    EXPECT_NE(ev.json_detail.find("detection"), std::string::npos);

    zm_closefd(client);
    link.stop();
}

// A client→server cmd-style Command (assign_recording) is delivered to the
// command handler with the cmd name + full payload; when the handler dispatches
// it onto the event bus (as zm-core does), a bus subscriber receives it.
TEST(WorkerLinkTest, CmdStyleCommandDispatchedToBus) {
    const std::string path = temp_socket_path(990);
    zm::WorkerLink link(/*monitor_id=*/15, path);

    std::string dispatched;
    auto sub = zm::EventBus::instance().subscribe(
        "plugin_event", [&](const std::string& m) { dispatched = m; });

    link.setCommandHandler([](const std::string& name, const std::string& args) {
        zm::WorkerLink::CommandResult r;
        if (name == "assign_recording") {
            zm::EventBus::instance().publish("plugin_event", args);  // mimic zm-core
            r.ok = true; r.message = "dispatched";
        } else {
            r.ok = false; r.message = "unknown";
        }
        return r;
    });
    ASSERT_TRUE(link.start());

    int client = connect_client(path);
    ASSERT_GE(client, 0);

    const char* cmd = R"({"cmd":"assign_recording","clip_token":"15-7-1",)"
                      R"("event_id":512,"dir":"/data/3/512","video_name":"512-video.mp4"})";
    write_msg(client, ss::MessageType::Command, ss::StreamId::Monitor, 0, cmd);

    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Response));
    json resp = json::parse(body.begin(), body.end());
    EXPECT_TRUE(resp["ok"]);

    // The full command JSON (with event_id + clip_token) reached the bus.
    ASSERT_FALSE(dispatched.empty());
    json d = json::parse(dispatched);
    EXPECT_EQ(d["cmd"], "assign_recording");
    EXPECT_EQ(d["event_id"], 512);
    EXPECT_EQ(d["clip_token"], "15-7-1");

    zm::EventBus::instance().unsubscribe("plugin_event", sub);
    zm_closefd(client);
    link.stop();
}

// Regression: a plugin that answers a command synchronously. zm-core's handler
// publishes the command on the bus; the plugin's subscriber publishes its result
// on the same thread, and zm-core's bus->socket bridge hands that result straight
// to WorkerLink::publishEventJson. When the handler ran under WorkerLink's mutex
// this self-deadlocked and the socket went dead (found with store_snapshot's
// snapshot_now). Both the Response and the result EVENT must now arrive.
TEST(WorkerLinkTest, CommandAnsweredSynchronouslyDoesNotDeadlock) {
    // A deadlock would hang link.stop() too; fail loudly instead of hanging ctest.
    std::atomic<bool> finished{false};
    std::thread watchdog([&] {
        for (int i = 0; i < 100 && !finished.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!finished.load()) {
            std::fprintf(stderr, "CommandAnsweredSynchronouslyDoesNotDeadlock: deadlocked\n");
            std::_Exit(1);
        }
    });

    const std::string path = temp_socket_path(985);
    zm::WorkerLink link(/*monitor_id=*/16, path);

    // zm-core's bridge: every bus event that isn't a command goes to the socket.
    auto bridge = zm::EventBus::instance().subscribe("plugin_event", [&](const std::string& m) {
        if (m.find("\"cmd\"") == std::string::npos) link.publishEventJson(m);
    });
    // The plugin: answers snapshot_now inline on the publisher's thread.
    auto plugin = zm::EventBus::instance().subscribe("plugin_event", [](const std::string& m) {
        json j = json::parse(m, nullptr, false);
        if (j.is_object() && j.value("cmd", std::string()) == "snapshot_now") {
            json ev = {{"event", "EventSnapshot"}, {"path", "/tmp/x.jpg"},
                       {"request_id", j.value("request_id", 0)}, {"ok", true}};
            zm::EventBus::instance().publish("plugin_event", ev.dump());
        }
    });
    link.setCommandHandler([](const std::string& name, const std::string& args) {
        zm::WorkerLink::CommandResult r;
        zm::EventBus::instance().publish("plugin_event", args);  // mimic zm-core
        r.ok = true; r.message = "dispatched: " + name;
        return r;
    });
    ASSERT_TRUE(link.start());

    int client = connect_client(path);
    ASSERT_GE(client, 0);
    write_msg(client, ss::MessageType::Command, ss::StreamId::Monitor, 0,
              R"({"cmd":"snapshot_now","request_id":77})");

    bool gotResponse = false, gotEvent = false;
    for (int i = 0; i < 20 && !(gotResponse && gotEvent); ++i) {
        if (!wait_readable(client, 2000)) break;
        ss::Header h;
        std::vector<uint8_t> body;
        if (!read_msg(client, h, &body)) break;
        if (h.type == static_cast<uint8_t>(ss::MessageType::Response)) {
            json resp = json::parse(body.begin(), body.end());
            EXPECT_EQ(resp["request_id"], 77);
            EXPECT_TRUE(resp["ok"]);
            gotResponse = true;
        } else if (h.type == static_cast<uint8_t>(ss::MessageType::Event)) {
            ss::MonitorEvent ev;
            if (ss::ParseEvent(body.data(), body.size(), ev) && ev.code == ss::kEventSnapshotSaved) {
                EXPECT_NE(ev.json_detail.find("\"request_id\":77"), std::string::npos);
                gotEvent = true;
            }
        }
    }
    EXPECT_TRUE(gotResponse);
    EXPECT_TRUE(gotEvent);

    zm::EventBus::instance().unsubscribe("plugin_event", plugin);
    zm::EventBus::instance().unsubscribe("plugin_event", bridge);
    zm_closefd(client);
    link.stop();
    finished.store(true);
    watchdog.join();
}

// A review_assets event (motion synopsis tube manifest) maps to the 0x0306
// extension code and its JSON rides in the json_detail TLV (proving the
// map_event_code + is_ai_code edits, without which it would land in the message
// tag and zm-api's ingest would break).
TEST(WorkerLinkTest, ReviewAssetsEvent) {
    const std::string path = temp_socket_path(975);
    zm::WorkerLink link(/*monitor_id=*/16, path);
    ASSERT_TRUE(link.start());

    int client = connect_client(path);
    ASSERT_GE(client, 0);
    ASSERT_TRUE(wait_registered(client));

    link.publishEventJson(
        R"({"type":"review_assets","event_id":512,"clip_token":"16-7-1",)"
        R"("tubes":[{"track_id":3}]})");

    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Event));
    ss::MonitorEvent ev;
    ASSERT_TRUE(ss::ParseEvent(body.data(), body.size(), ev));
    EXPECT_EQ(ev.code, ss::kEventReviewAssets);
    EXPECT_FALSE(ev.json_detail.empty());          // rode in TLV 0x10, not the message tag
    EXPECT_TRUE(ev.message.empty());
    EXPECT_NE(ev.json_detail.find("16-7-1"), std::string::npos);

    zm_closefd(client);
    link.stop();
}

// stream_auth_failed maps to 0x0402 with JSON detail, and as a status event it
// becomes the on-connect snapshot a later client receives; an analysis event
// published afterwards does not replace it.
TEST(WorkerLinkTest, StreamAuthFailedIsJsonStatusAndSnapshot) {
    const std::string path = temp_socket_path(965);
    zm::WorkerLink link(/*monitor_id=*/17, path);
    ASSERT_TRUE(link.start());

    int first = connect_client(path);
    ASSERT_GE(first, 0);
    ASSERT_TRUE(wait_registered(first));

    link.publishEventJson(R"({"type":"stream_auth_failed","stream_id":0,"attempt":2,"retry_in_sec":120})");
    link.publishEventJson(R"({"type":"detection","detections":[]})");

    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(first, h, &body));
    ss::MonitorEvent ev;
    ASSERT_TRUE(ss::ParseEvent(body.data(), body.size(), ev));
    EXPECT_EQ(ev.code, ss::kEventStreamAuthFailed);
    EXPECT_TRUE(ev.message.empty());
    EXPECT_NE(ev.json_detail.find("\"retry_in_sec\":120"), std::string::npos);

    // A client connecting now gets the auth failure as its snapshot, not the detection.
    int second = connect_client(path);
    ASSERT_GE(second, 0);
    ASSERT_TRUE(wait_readable(second, 2000));
    ASSERT_TRUE(read_msg(second, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Event));
    ASSERT_TRUE(ss::ParseEvent(body.data(), body.size(), ev));
    EXPECT_EQ(ev.code, ss::kEventStreamAuthFailed);

    zm_closefd(first);
    zm_closefd(second);
    link.stop();
}

// worker_state and stream health are replayed side by side: publishing one must
// not hide the other from a client that connects later.
// Capture skips copying frames nobody reads: wantsMedia is false with no media
// subscriber (except video keyframes, cached for late joiners), true while a
// client wants media, and false again after it subscribes to events only or leaves.
TEST(WorkerLinkTest, WantsMediaTracksMediaSubscribers) {
    const std::string path = temp_socket_path(967);
    zm::WorkerLink link(/*monitor_id=*/20, path);
    ASSERT_TRUE(link.start());
    EXPECT_FALSE(link.wantsMedia(false));
    EXPECT_TRUE(link.wantsMedia(true));

    int fd = connect_client(path);
    ASSERT_GE(fd, 0);
    ASSERT_TRUE(wait_registered(fd));
    EXPECT_TRUE(link.wantsMedia(false));  // canonical consumers get media by default

    send_subscribe(fd, /*video=*/false, /*audio=*/false, /*events=*/true);
    ASSERT_TRUE(wait_registered(fd));      // the Subscribe has been processed
    EXPECT_FALSE(link.wantsMedia(false));

    send_subscribe(fd, /*video=*/true);
    ASSERT_TRUE(wait_registered(fd));
    EXPECT_TRUE(link.wantsMedia(false));

    zm_closefd(fd);
    bool cleared = false;
    for (int i = 0; i < 100 && !cleared; ++i) {
        cleared = !link.wantsMedia(false);
        if (!cleared) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_TRUE(cleared);
    link.stop();
}

TEST(WorkerLinkTest, WorkerStateAndHealthBothReplayedOnConnect) {
    const std::string path = temp_socket_path(966);
    zm::WorkerLink link(/*monitor_id=*/19, path);
    ASSERT_TRUE(link.start());

    link.publishEventJson(R"({"type":"connection_failed","stream_id":0,"error":"no such file"})");
    link.publishEventJson(R"({"type":"worker_state","state":"running","reason":"configured","pipeline_hash":null})");
    link.publishEventJson(R"({"type":"detection","detections":[]})");

    int fd = connect_client(path);
    ASSERT_GE(fd, 0);
    ASSERT_TRUE(wait_readable(fd, 2000));
    std::vector<uint16_t> codes;
    ss::Header h;
    std::vector<uint8_t> body;
    for (int i = 0; i < 2 && read_msg(fd, h, &body); ++i) {
        ss::MonitorEvent ev;
        ASSERT_TRUE(ss::ParseEvent(body.data(), body.size(), ev));
        codes.push_back(ev.code);
    }
    EXPECT_EQ(codes, (std::vector<uint16_t>{ss::kEventWorkerState, ss::kEventConnectionFailed}));

    zm_closefd(fd);
    link.stop();
}

// After a configure, a client that connects must not be told of the old pipeline's
// failure or shown its camera. The worker state stays.
TEST(WorkerLinkTest, StoppedPipelineLeavesNothingForLateClients) {
    const std::string path = temp_socket_path(965);
    zm::WorkerLink link(/*monitor_id=*/19, path);
    ASSERT_TRUE(link.start());

    link.publishEventJson(R"({"type":"connection_failed","stream_id":0,"error":"old camera"})");
    link.sendMedia(0, /*keyframe=*/true, 1000, std::make_shared<const std::vector<uint8_t>>(100, uint8_t{1}));
    link.publishEventJson(R"({"type":"worker_state","state":"configuring","reason":"configure"})");
    link.forgetPipeline();

    int fd = connect_client(path);
    ASSERT_GE(fd, 0);
    ss::Header h;
    std::vector<uint8_t> body;
    ss::MonitorEvent ev;
    ASSERT_TRUE(read_msg(fd, h, &body));
    ASSERT_TRUE(ss::ParseEvent(body.data(), body.size(), ev));
    EXPECT_EQ(ev.code, ss::kEventWorkerState);
    EXPECT_FALSE(wait_readable(fd, 300)) << "something of the old pipeline was replayed";

    // The new pipeline's own health is replayed as usual.
    link.publishEventJson(R"({"type":"connection_failed","stream_id":0,"error":"new camera"})");
    int late = connect_client(path);
    ASSERT_GE(late, 0);
    ASSERT_TRUE(read_msg(late, h, &body));   // worker state
    ASSERT_TRUE(wait_readable(late, 2000));
    ASSERT_TRUE(read_msg(late, h, &body));
    ASSERT_TRUE(ss::ParseEvent(body.data(), body.size(), ev));
    EXPECT_EQ(ev.code, ss::kEventConnectionFailed);

    zm_closefd(fd);
    zm_closefd(late);
    link.stop();
}

// A peer whose uid is not a control uid still gets events, but its Commands are
// answered "forbidden" without reaching the handler and its Talkback is dropped.
TEST(WorkerLinkTest, ObserverCannotCommandOrTalk) {
    const std::string path = temp_socket_path(960);
    zm::WorkerLink link(/*monitor_id=*/18, path, observer_config());
    std::atomic<int> commands{0}, talkback{0};
    link.setCommandHandler([&](const std::string&, const std::string&) {
        commands++;
        return zm::WorkerLink::CommandResult{true, "ran", ""};
    });
    link.setTalkbackHandler([&](uint32_t, int64_t, const std::string&) { talkback++; });
    ASSERT_TRUE(link.start());

    int client = connect_client(path);
    ASSERT_GE(client, 0);
    write_msg(client, ss::MessageType::Talkback, ss::StreamId::Audio, 0, std::string("\x56\x56\x00\x00audio", 9));
    write_msg(client, ss::MessageType::Command, ss::StreamId::Monitor, 0,
              R"({"cmd":"stop","request_id":9})");

    bool gotForbidden = false;
    for (int i = 0; i < 10 && !gotForbidden; ++i) {
        ASSERT_TRUE(wait_readable(client, 2000));
        ss::Header h;
        std::vector<uint8_t> body;
        ASSERT_TRUE(read_msg(client, h, &body));
        if (h.type != static_cast<uint8_t>(ss::MessageType::Response)) continue;
        json resp = json::parse(body.begin(), body.end());
        EXPECT_EQ(resp["request_id"], 9);
        EXPECT_FALSE(resp["ok"]);
        EXPECT_EQ(resp["message"], "forbidden");
        gotForbidden = true;
    }
    EXPECT_TRUE(gotForbidden);
    EXPECT_EQ(commands.load(), 0);
    EXPECT_EQ(talkback.load(), 0);

    // Still an observer of events.
    link.publishEventJson(R"({"type":"motion","pixels":7})");
    ASSERT_TRUE(wait_readable(client, 2000));
    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Event));

    zm_closefd(client);
    link.stop();
}

// The default (no control_uids) accepts this process's own uid, which is what
// every other test in this file relies on; make that explicit.
TEST(WorkerLinkTest, OwnUidIsControlByDefault) {
    const std::string path = temp_socket_path(955);
    zm::WorkerLink link(/*monitor_id=*/19, path);
    std::atomic<int> commands{0};
    link.setCommandHandler([&](const std::string&, const std::string&) {
        commands++;
        return zm::WorkerLink::CommandResult{true, "ran", ""};
    });
    ASSERT_TRUE(link.start());
    int client = connect_client(path);
    ASSERT_GE(client, 0);
    write_msg(client, ss::MessageType::Command, ss::StreamId::Monitor, 0, R"({"name":"status","request_id":1})");
    ASSERT_TRUE(wait_readable(client, 2000));
    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(client, h, &body));
    ASSERT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Response));
    EXPECT_TRUE(json::parse(body.begin(), body.end())["ok"]);
    EXPECT_EQ(commands.load(), 1);
    zm_closefd(client);
    link.stop();
}

// The worker hello is the first frame; control peers see the control-only
// fields and control_peer=true, observers see neither.
TEST(WorkerLinkTest, WorkerHelloFirstAndTailoredToPeer) {
    const std::string path = temp_socket_path(950);
    const std::string pub = R"({"state":"running","monitor_id":20,"pipeline_hash":"sha256:ab"})";
    const std::string extra = R"({"secrets_fingerprint":"sha256:cd"})";

    auto first_frame = [&](const zm::WorkerLink::Config& cfg) {
        zm::WorkerLink link(/*monitor_id=*/20, path, cfg);
        link.setSnapshotJson(R"({"type":"state_changed","state":"IDLE"})");  // must come after the hello
        link.setWorkerHello(pub, extra);
        EXPECT_TRUE(link.start());
        int client = connect_client(path);
        EXPECT_GE(client, 0);
        EXPECT_TRUE(wait_readable(client, 2000));
        ss::Header h;
        std::vector<uint8_t> body;
        EXPECT_TRUE(read_msg(client, h, &body));
        zm_closefd(client);
        link.stop();
        EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::WorkerHello));
        return json::parse(body.begin(), body.end(), nullptr, false);
    };

    const json asControl = first_frame(zm::WorkerLink::Config{});
    EXPECT_EQ(asControl["state"], "running");
    EXPECT_EQ(asControl["control_peer"], true);
    EXPECT_EQ(asControl["secrets_fingerprint"], "sha256:cd");

    const json asObserver = first_frame(observer_config());
    EXPECT_EQ(asObserver["control_peer"], false);
    EXPECT_FALSE(asObserver.contains("secrets_fingerprint"));
    EXPECT_EQ(asObserver["pipeline_hash"], "sha256:ab");
}

// The alarm state goes out as the canonical state_changed event (ids, name and
// cause in their own TLVs, as zmc sends them) and is replayed to late clients
// without hiding the stream health snapshot.
TEST(WorkerLinkTest, AlarmStateIsCanonicalAndReplayed) {
    const std::string path = temp_socket_path(970);
    zm::WorkerLink link(/*monitor_id=*/21, path);
    ASSERT_TRUE(link.start());
    link.publishEventJson(R"({"type":"connection_restored","stream_id":0})");
    link.publishEventJson(R"({"type":"state_changed","state":"ALARM","state_id":3,"prev_state_id":1,)"
                          R"("cause":"detection","score":87,"forced":false})");

    int client = connect_client(path);
    ASSERT_GE(client, 0);
    bool sawAlarm = false, sawHealth = false;
    for (int i = 0; i < 6 && !(sawAlarm && sawHealth); ++i) {
        ss::Header h;
        std::vector<uint8_t> body;
        ASSERT_TRUE(read_msg(client, h, &body));
        if (h.type != static_cast<uint8_t>(ss::MessageType::Event)) continue;
        ss::MonitorEvent ev;
        ASSERT_TRUE(ss::ParseEvent(body.data(), body.size(), ev));
        if (ev.code == ss::kEventConnectionRestored) sawHealth = true;
        if (ev.code == ss::kEventStateChanged) {
            sawAlarm = true;
            EXPECT_TRUE(ev.has_state_id);
            EXPECT_EQ(ev.state_id, 3u);
            EXPECT_TRUE(ev.has_prev_state_id);
            EXPECT_EQ(ev.prev_state_id, 1u);
            EXPECT_EQ(ev.state_name, "ALARM");
            EXPECT_EQ(ev.message, "detection");
            EXPECT_NE(ev.json_detail.find("\"score\":87"), std::string::npos);
        }
    }
    EXPECT_TRUE(sawAlarm);
    EXPECT_TRUE(sawHealth);
    zm_closefd(client);
    link.stop();
}

TEST(WorkerLinkTest, PeriodicStats) {
    const std::string path = temp_socket_path();
    zm::WorkerLink::Config cfg;
    cfg.stats_interval = std::chrono::milliseconds(100);
    zm::WorkerLink link(/*monitor_id=*/5, path, cfg);
    ASSERT_TRUE(link.start());

    int client = connect_client(path);
    ASSERT_GE(client, 0);

    // No snapshot and no events, so the first frame the consumer sees is a
    // periodic Stats frame emitted on the configured interval.
    ss::Header h;
    std::vector<uint8_t> body;
    ASSERT_TRUE(read_msg(client, h, &body));
    EXPECT_EQ(h.type, static_cast<uint8_t>(ss::MessageType::Stats));
    uint64_t sent = 0, dropped = 0;
    EXPECT_TRUE(ss::ParseStats(body.data(), body.size(), sent, dropped));

    zm_closefd(client);
    link.stop();
}

TEST(WorkerLinkTest, StatsCarryTheFrameRates) {
    const std::string path = temp_socket_path();
    zm::WorkerLink::Config cfg;
    cfg.stats_interval = std::chrono::milliseconds(200);
    zm::WorkerLink link(/*monitor_id=*/5, path, cfg);
    link.setCaptureStream(0);
    ASSERT_TRUE(link.start());
    int client = connect_client(path);
    ASSERT_GE(client, 0);

    for (int i = 0; i < 20; ++i) link.frameRates().captured(0);
    for (int i = 0; i < 10; ++i) link.frameRates().analysed(&link);
    ss::Header h;
    std::vector<uint8_t> body;
    double capture = 0, analysis = 0;
    ASSERT_TRUE(read_msg(client, h, &body));
    ASSERT_TRUE(ss::ParseStatsRates(body.data(), body.size(), capture, analysis));
    EXPECT_GT(analysis, 0);
    EXPECT_LE(analysis, 50);   // 10 in at least 0.2 s
    EXPECT_NEAR(capture, 2 * analysis, 0.01);

    zm_closefd(client);
    link.stop();
}

// Any peer the socket admits can send anything; none of it may stop the worker.
TEST(WorkerLinkTest, BadlyTypedMessagesDoNotStopTheWorker) {
    const std::string path = temp_socket_path(60);
    zm::WorkerLink link(1, path);
    link.setCommandHandler([](const std::string&, const std::string&) {
        return zm::WorkerLink::CommandResult{true, "pong", ""};
    });
    ASSERT_TRUE(link.start());
    int fd = connect_client(path);
    ASSERT_GE(fd, 0);
    write_msg(fd, ss::MessageType::Subscribe, ss::StreamId::Monitor, 0, R"({"video":"yes","audio":1,"events":null})");
    write_msg(fd, ss::MessageType::Command, ss::StreamId::Monitor, 0, R"({"cmd":7,"request_id":"x"})");
    write_msg(fd, ss::MessageType::Command, ss::StreamId::Monitor, 0, R"({"cmd":"ping","request_id":9})");
    bool answered = false;
    while (!answered && wait_readable(fd, 2000)) {
        ss::Header h{};
        std::vector<uint8_t> body;
        if (!read_msg(fd, h, &body)) break;
        if (h.type != static_cast<uint8_t>(ss::MessageType::Response)) continue;
        answered = json::parse(body.begin(), body.end()).value("request_id", 0) == 9;
    }
    EXPECT_TRUE(answered);
    zm_closefd(fd);
    link.stop();
}

// Runs `work` on its own thread. If it is still going after `limit`, the client
// is closed so a blocked write returns and the test fails instead of hanging.
bool finishes_within(std::chrono::seconds limit, int client_fd, const std::function<void()>& work) {
    std::atomic<bool> done{false};
    std::thread t([&] { work(); done = true; });
    const auto until = std::chrono::steady_clock::now() + limit;
    while (!done && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const bool ok = done;
    if (!ok) zm_closefd(client_fd);
    t.join();
    return ok;
}

// sendMedia runs on the capture thread, so one stopped viewer must not hold it.
TEST(WorkerLinkTest, ClientThatStopsReadingDoesNotBlockCapture) {
    const std::string path = temp_socket_path(61);
    zm::WorkerLink::Config cfg;
    cfg.queue_max_bytes = 2 * 1024 * 1024;
    zm::WorkerLink link(1, path, cfg);
    ASSERT_TRUE(link.start());
    int fd = connect_client(path);
    ASSERT_GE(fd, 0);
    for (int i = 0; i < 200 && !link.wantsMedia(false); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_TRUE(link.wantsMedia(false));

    auto payload = std::make_shared<const std::vector<uint8_t>>(256 * 1024, uint8_t{7});
    const bool sent = finishes_within(std::chrono::seconds(3), fd, [&] {
        for (int i = 0; i < 200; ++i) link.sendMedia(1, i % 25 == 0, i * 40000, payload);   // 50 MB
    });
    ASSERT_TRUE(sent) << "sendMedia blocked on a client that is not reading";

    // What was kept for the client is bounded, even with a message half written.
    ASSERT_TRUE(finishes_within(std::chrono::seconds(3), fd, [&] { link.stop(); }));
    size_t got = 0;
    std::vector<uint8_t> buf(1 << 16);
    for (ssize_t n; (n = zm_readfd(fd, buf.data(), buf.size())) > 0;) got += static_cast<size_t>(n);
    EXPECT_LT(got, 4u * 1024 * 1024);
    zm_closefd(fd);
}

// A frame bigger than the socket's buffer goes out in pieces; the rest must
// follow as soon as the client has room, not at the loop's next timeout.
TEST(WorkerLinkTest, LargeFramesArriveWithoutDelay) {
    const std::string path = temp_socket_path(63);
    zm::WorkerLink link(1, path);
    ASSERT_TRUE(link.start());
    int fd = connect_client(path);
    ASSERT_GE(fd, 0);
    for (int i = 0; i < 200 && !link.wantsMedia(false); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    auto payload = std::make_shared<const std::vector<uint8_t>>(1024 * 1024, uint8_t{7});
    std::vector<uint8_t> buf(1 << 16);
    std::chrono::steady_clock::duration waited{};
    for (int i = 0; i < 10; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(40));  // frames are spaced out
        const auto begin = std::chrono::steady_clock::now();
        link.sendMedia(1, false, i * 40000, payload);
        for (size_t got = 0; got < payload->size();) {
            const ssize_t n = zm_readfd(fd, buf.data(), buf.size());
            ASSERT_GT(n, 0);
            got += static_cast<size_t>(n);
        }
        waited += std::chrono::steady_clock::now() - begin;
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(waited).count();
    EXPECT_LT(ms, 500);
    zm_closefd(fd);
    link.stop();
}

TEST(WorkerLinkTest, ClientStalledTooLongIsDisconnected) {
    const std::string path = temp_socket_path(62);
    zm::WorkerLink::Config cfg;
    cfg.stall_timeout = std::chrono::milliseconds(300);
    zm::WorkerLink link(1, path, cfg);
    ASSERT_TRUE(link.start());
    int fd = connect_client(path);
    ASSERT_GE(fd, 0);
    for (int i = 0; i < 200 && !link.wantsMedia(false); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    auto payload = std::make_shared<const std::vector<uint8_t>>(256 * 1024, uint8_t{7});
    const bool dropped = finishes_within(std::chrono::seconds(4), fd, [&] {
        while (link.wantsMedia(false)) {
            link.sendMedia(1, true, 0, payload);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });
    EXPECT_TRUE(dropped);
    if (dropped) zm_closefd(fd);
    link.stop();
}

#if defined(_WIN32)
// --control-sid takes a SID or an account name; both resolve to the SID string.
TEST(WorkerLinkTest, WindowsSidResolution) {
    EXPECT_EQ(zm::own_sid().rfind("S-1-", 0), 0u);
    std::string sid, err;
    ASSERT_TRUE(zm::resolve_sid("s-1-5-18", sid, err)) << err;
    EXPECT_EQ(sid, "S-1-5-18");
    ASSERT_TRUE(zm::resolve_sid("NT AUTHORITY\\SYSTEM", sid, err)) << err;
    EXPECT_EQ(sid, "S-1-5-18");
    EXPECT_FALSE(zm::resolve_sid("S-1-not-a-sid", sid, err));
    EXPECT_FALSE(zm::resolve_sid("no-such-account-zm-test", sid, err));
}
#endif
