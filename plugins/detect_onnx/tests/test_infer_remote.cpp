#include "infer_remote.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

using namespace zm::infer;

namespace {

std::string sock_path(const char* tag) {
    return "/tmp/zm_infer_test_" + std::to_string(::getpid()) + "_" + tag + ".sock";
}

Letterbox lb_for(int net) {
    Letterbox lb;
    lb.net = net; lb.src_w = 1920; lb.src_h = 1080; lb.scale = 0.5f; lb.pad_x = 3; lb.pad_y = 7;
    return lb;
}

// A fake engine: one box whose fields echo what arrived, so the test can check
// the tensor, letterbox, confidence and allow list crossed the wire intact.
InferServer::InferFn echo_infer() {
    return [](const ModelRef& model, const float* chw, const Letterbox& lb, float conf,
              const std::vector<int>& allow) {
        Box b;
        b.x = chw[0];
        b.y = chw[static_cast<size_t>(3) * model.net * model.net - 1];
        b.w = static_cast<float>(lb.src_w);
        b.h = static_cast<float>(lb.pad_y);
        b.confidence = conf;
        b.class_id = allow.empty() ? -1 : allow.back();
        return std::vector<Box>{b};
    };
}

InferServer::LoadFn accept_models(std::atomic<int>* loads = nullptr) {
    return [loads](const ModelRef& model, std::string& err) {
        if (loads) ++*loads;
        if (model.path == "/missing.onnx") { err = "no such model"; return false; }
        return true;
    };
}

RemoteInferClient::Config client_cfg(const std::string& path, int net = 32) {
    RemoteInferClient::Config c;
    c.endpoint = path; c.model = {"/models/yolo.onnx", net, ""};
    c.timeout_ms = 500; c.backoff_min_ms = 50; c.backoff_max_ms = 200;
    return c;
}

}  // namespace

TEST(InferRemote, SubmitRoundTrip) {
    const std::string path = sock_path("rt");
    InferServer srv({path, {}, "test", 3, nullptr}, accept_models(), echo_infer());
    std::string err;
    ASSERT_TRUE(srv.start(err)) << err;

    RemoteInferClient cli(client_cfg(path));
    const int net = 32;
    std::vector<float> chw(static_cast<size_t>(3) * net * net, 0.25f);
    chw.front() = 1.5f; chw.back() = -2.5f;
    auto boxes = cli.infer(chw.data(), lb_for(net), 0.4f, {0, 2, 7});
    ASSERT_TRUE(boxes.has_value());
    ASSERT_EQ(boxes->size(), 1u);
    EXPECT_FLOAT_EQ((*boxes)[0].x, 1.5f);
    EXPECT_FLOAT_EQ((*boxes)[0].y, -2.5f);
    EXPECT_FLOAT_EQ((*boxes)[0].w, 1920.f);
    EXPECT_FLOAT_EQ((*boxes)[0].h, 7.f);
    EXPECT_FLOAT_EQ((*boxes)[0].confidence, 0.4f);
    EXPECT_EQ((*boxes)[0].class_id, 7);

    // Same connection, second request, empty allow list.
    boxes = cli.infer(chw.data(), lb_for(net), 0.9f, {});
    ASSERT_TRUE(boxes.has_value());
    EXPECT_EQ((*boxes)[0].class_id, -1);
    EXPECT_EQ(srv.requests(), 2u);
    EXPECT_EQ(cli.dropped(), 0u);
    srv.stop();
}

TEST(InferRemote, ManyClientsShareOneServer) {
    const std::string path = sock_path("many");
    std::atomic<int> loads{0};
    InferServer srv({path, {}, "test", 0, nullptr}, accept_models(&loads), echo_infer());
    std::string err;
    ASSERT_TRUE(srv.start(err)) << err;

    std::atomic<int> ok{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; ++t)
        threads.emplace_back([&, t] {
            RemoteInferClient cli(client_cfg(path));
            std::vector<float> chw(3 * 32 * 32, static_cast<float>(t));
            for (int i = 0; i < 20; ++i) {
                auto b = cli.infer(chw.data(), lb_for(32), 0.5f, {});
                if (b && b->size() == 1 && (*b)[0].x == static_cast<float>(t)) ++ok;
            }
        });
    for (auto& th : threads) th.join();
    EXPECT_EQ(ok.load(), 120);  // every client got its own answers back
    EXPECT_EQ(srv.requests(), 120u);
    srv.stop();
}

TEST(InferRemote, DaemonDownDropsWithoutBlockingThenRecovers) {
    const std::string path = sock_path("down");
    std::vector<std::pair<bool, std::string>> states;
    auto cfg = client_cfg(path);
    cfg.on_state = [&](bool up, const std::string& why) { states.emplace_back(up, why); };
    RemoteInferClient cli(cfg);
    std::vector<float> chw(3 * 32 * 32, 0.f);

    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 50; ++i) EXPECT_FALSE(cli.infer(chw.data(), lb_for(32), 0.5f, {}).has_value());
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    EXPECT_LT(ms, 400) << "calls during backoff must return at once";
    ASSERT_EQ(states.size(), 1u) << "down is reported once, not per dropped frame";
    EXPECT_FALSE(states[0].first);
    EXPECT_EQ(cli.dropped(), 50u);

    InferServer srv({path, {}, "test", 0, nullptr}, accept_models(), echo_infer());
    std::string err;
    ASSERT_TRUE(srv.start(err)) << err;
    bool recovered = false;
    for (int i = 0; i < 100 && !recovered; ++i) {
        recovered = cli.infer(chw.data(), lb_for(32), 0.5f, {}).has_value();
        if (!recovered) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_TRUE(recovered);
    ASSERT_EQ(states.size(), 2u);
    EXPECT_TRUE(states[1].first);
    srv.stop();
}

TEST(InferRemote, SlowInferenceTimesOutAndReconnects) {
    const std::string path = sock_path("slow");
    std::atomic<bool> slow{true};
    InferServer srv({path, {}, "test", 0, nullptr}, accept_models(),
                    [&](const ModelRef&, const float*, const Letterbox&, float, const std::vector<int>&) {
                        if (slow.load()) std::this_thread::sleep_for(std::chrono::milliseconds(300));
                        return std::vector<Box>(2);
                    });
    std::string err;
    ASSERT_TRUE(srv.start(err)) << err;
    auto cfg = client_cfg(path);
    cfg.timeout_ms = 100;
    RemoteInferClient cli(cfg);
    std::vector<float> chw(3 * 32 * 32, 0.f);
    EXPECT_FALSE(cli.infer(chw.data(), lb_for(32), 0.5f, {}).has_value());  // deadline passed
    EXPECT_FALSE(cli.connected());

    slow.store(false);
    std::optional<std::vector<Box>> got;
    for (int i = 0; i < 100 && !got; ++i) {
        got = cli.infer(chw.data(), lb_for(32), 0.5f, {});
        if (!got) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(got->size(), 2u);  // the late answer to the first request was not mistaken for this one
    srv.stop();
}

TEST(InferRemote, EngineErrorDropsOneRequestAndKeepsTheConnection) {
    const std::string path = sock_path("err");
    std::atomic<int> calls{0};
    std::string reported;
    InferServer::Config sc{path, {}, "test", 0, [&](const std::string& e) { reported = e; }};
    InferServer srv(sc, accept_models(),
                    [&](const ModelRef&, const float*, const Letterbox&, float, const std::vector<int>&) {
                        if (++calls == 1) throw std::runtime_error("CUDA failure 700");
                        return std::vector<Box>(1);
                    });
    std::string err;
    ASSERT_TRUE(srv.start(err)) << err;
    RemoteInferClient cli(client_cfg(path));
    std::vector<float> chw(3 * 32 * 32, 0.f);
    EXPECT_FALSE(cli.infer(chw.data(), lb_for(32), 0.5f, {}).has_value());
    EXPECT_EQ(reported, "CUDA failure 700");
    EXPECT_TRUE(cli.connected());
    EXPECT_TRUE(cli.infer(chw.data(), lb_for(32), 0.5f, {}).has_value());
    EXPECT_EQ(srv.errors(), 1u);
    srv.stop();
}

TEST(InferRemote, OtherUidsAndBadModelsAreRefused) {
    const std::string path = sock_path("uid");
    std::atomic<int> loads{0};
    InferServer srv({path, {static_cast<uint32_t>(::geteuid()) + 4242}, "test", 0, nullptr},
                    accept_models(&loads), echo_infer());
    std::string err;
    ASSERT_TRUE(srv.start(err)) << err;
    std::string why;
    auto cfg = client_cfg(path);
    cfg.on_state = [&](bool, const std::string& w) { why = w; };
    RemoteInferClient cli(cfg);
    std::vector<float> chw(3 * 32 * 32, 0.f);
    EXPECT_FALSE(cli.infer(chw.data(), lb_for(32), 0.5f, {}).has_value());
    EXPECT_NE(why.find("refused"), std::string::npos) << why;
    EXPECT_EQ(loads.load(), 0) << "a refused peer must not reach the model loader";
    srv.stop();

    const std::string path2 = sock_path("model");
    InferServer srv2({path2, {}, "test", 0, nullptr}, accept_models(), echo_infer());
    ASSERT_TRUE(srv2.start(err)) << err;
    auto cfg2 = client_cfg(path2);
    cfg2.model.path = "/missing.onnx";
    cfg2.on_state = [&](bool, const std::string& w) { why = w; };
    RemoteInferClient cli2(cfg2);
    EXPECT_FALSE(cli2.infer(chw.data(), lb_for(32), 0.5f, {}).has_value());
    EXPECT_NE(why.find("no such model"), std::string::npos) << why;
    srv2.stop();
}

// ---------------------------------------------------------------------------
// Daemon hardening: one daemon per socket, bounded sessions, no idle squatters,
// checked model paths, and a server that survives a throwing callback.
// ---------------------------------------------------------------------------
namespace {

int raw_connect(const std::string& path) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::snprintf(a.sun_path, sizeof(a.sun_path), "%s", path.c_str());
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { ::close(fd); return -1; }
    return fd;
}

// Read until the peer closes or `ms` pass; true when it closed.
bool closed_within(int fd, int ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    uint8_t b[256];
    while (std::chrono::steady_clock::now() < end) {
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, 20) > 0) {
            const ssize_t n = ::recv(fd, b, sizeof(b), 0);
            if (n <= 0) return true;
        }
    }
    return false;
}

InferServer::Config server_cfg(const std::string& path) {
    InferServer::Config c;
    c.socket_path = path;
    c.version = "test";
    return c;
}

}  // namespace

TEST(InferRemote, SecondDaemonOnTheSameSocketIsRefused) {
    const std::string path = sock_path("lock");
    InferServer a(server_cfg(path), accept_models(), echo_infer());
    std::string err;
    ASSERT_TRUE(a.start(err)) << err;

    InferServer b(server_cfg(path), accept_models(), echo_infer());
    EXPECT_FALSE(b.start(err)) << "a second daemon must not unlink and rebind a live socket";
    EXPECT_NE(err.find("lock"), std::string::npos) << err;

    RemoteInferClient cli(client_cfg(path));
    std::vector<float> chw(3 * 32 * 32, 0.f);
    EXPECT_TRUE(cli.infer(chw.data(), lb_for(32), 0.5f, {}).has_value()) << "the first daemon still serves";
    a.stop();

    InferServer c(server_cfg(path), accept_models(), echo_infer());
    EXPECT_TRUE(c.start(err)) << "the lock goes with the daemon that held it: " << err;
    c.stop();
}

TEST(InferRemote, PeerThatNeverRegistersIsDropped) {
    const std::string path = sock_path("idle");
    auto cfg = server_cfg(path);
    cfg.register_timeout_ms = 150;
    InferServer srv(cfg, accept_models(), echo_infer());
    std::string err;
    ASSERT_TRUE(srv.start(err)) << err;
    const int fd = raw_connect(path);
    ASSERT_GE(fd, 0);
    EXPECT_TRUE(closed_within(fd, 2000)) << "a connect-and-sit peer must not hold a session";
    ::close(fd);

    // A registered client may then sit idle (detection is motion-gated).
    RemoteInferClient cli(client_cfg(path));
    std::vector<float> chw(3 * 32 * 32, 0.f);
    ASSERT_TRUE(cli.infer(chw.data(), lb_for(32), 0.5f, {}).has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    EXPECT_TRUE(cli.infer(chw.data(), lb_for(32), 0.5f, {}).has_value());
    srv.stop();
}

TEST(InferRemote, SessionsPastTheCapAreRefused) {
    const std::string path = sock_path("cap");
    auto cfg = server_cfg(path);
    cfg.max_clients = 2;
    InferServer srv(cfg, accept_models(), echo_infer());
    std::string err;
    ASSERT_TRUE(srv.start(err)) << err;
    std::vector<float> chw(3 * 32 * 32, 0.f);
    RemoteInferClient a(client_cfg(path)), b(client_cfg(path));
    ASSERT_TRUE(a.infer(chw.data(), lb_for(32), 0.5f, {}).has_value());
    ASSERT_TRUE(b.infer(chw.data(), lb_for(32), 0.5f, {}).has_value());

    std::string why;
    auto c3 = client_cfg(path);
    c3.on_state = [&](bool, const std::string& w) { why = w; };
    RemoteInferClient c(c3);
    EXPECT_FALSE(c.infer(chw.data(), lb_for(32), 0.5f, {}).has_value());
    EXPECT_NE(why.find("limit"), std::string::npos) << why;
    EXPECT_EQ(srv.clients(), 2);
    srv.stop();
}

TEST(InferRemote, UnsafeModelPathsAndTooManyModelsAreRejected) {
    const std::string path = sock_path("paths");
    std::atomic<int> loads{0};
    auto cfg = server_cfg(path);
    cfg.max_models = 2;
    InferServer srv(cfg, accept_models(&loads), echo_infer());
    std::string err;
    ASSERT_TRUE(srv.start(err)) << err;
    std::vector<float> chw(3 * 32 * 32, 0.f);
    auto try_model = [&](const std::string& model, std::string* why) {
        auto c = client_cfg(path);
        c.model.path = model;
        c.on_state = [why](bool, const std::string& w) { if (why) *why = w; };
        RemoteInferClient cli(c);
        return cli.infer(chw.data(), lb_for(32), 0.5f, {}).has_value();
    };
    std::string why;
    EXPECT_FALSE(try_model("models/yolo.onnx", &why));
    EXPECT_NE(why.find("absolute"), std::string::npos) << why;
    EXPECT_FALSE(try_model("/models/../etc/passwd", &why));
    EXPECT_FALSE(try_model(std::string("/models/a\0b.onnx", 16), &why));
    EXPECT_EQ(loads.load(), 0) << "rejected paths must not reach the loader";

    EXPECT_TRUE(try_model("/models/a.onnx", nullptr));
    EXPECT_TRUE(try_model("/models/b.onnx", nullptr));
    EXPECT_TRUE(try_model("/models/a.onnx", nullptr)) << "a known model doesn't count again";
    EXPECT_FALSE(try_model("/models/c.onnx", &why));
    EXPECT_NE(why.find("models"), std::string::npos) << why;
    EXPECT_EQ(loads.load(), 3);
    srv.stop();
}

// model_format changes how the daemon reads the model, so it goes with the request and
// two of them are two models. "auto" is the same as leaving it out.
TEST(InferRemote, TheModelFormatReachesTheDaemon) {
    const std::string path = sock_path("format");
    std::mutex mu;
    std::vector<std::string> loaded, ran;
    InferServer srv(server_cfg(path),
                    [&](const ModelRef& m, std::string&) {
                        std::lock_guard<std::mutex> lk(mu);
                        loaded.push_back(m.format);
                        return true;
                    },
                    [&](const ModelRef& m, const float*, const Letterbox&, float, const std::vector<int>&) {
                        std::lock_guard<std::mutex> lk(mu);
                        ran.push_back(m.format);
                        return std::vector<Box>{};
                    });
    std::string err;
    ASSERT_TRUE(srv.start(err)) << err;
    const std::vector<float> chw(3 * 32 * 32, 0.f);
    for (const char* format : {"", "auto", "yolox"}) {
        auto c = client_cfg(path);
        c.model.format = format;
        RemoteInferClient cli(c);
        EXPECT_TRUE(cli.infer(chw.data(), lb_for(32), 0.5f, {}).has_value());
    }
    srv.stop();
    EXPECT_EQ(ran, (std::vector<std::string>{"", "", "yolox"}));
    EXPECT_EQ(std::set<std::string>(loaded.begin(), loaded.end()), (std::set<std::string>{"", "yolox"}));
}

TEST(InferRemote, ThrowingLoaderDoesNotTakeTheServerDown) {
    const std::string path = sock_path("throw");
    InferServer srv(server_cfg(path),
                    [](const ModelRef& model, std::string&) -> bool {
                        if (model.path == "/models/boom.onnx") throw std::bad_alloc();
                        return true;
                    },
                    echo_infer());
    std::string err;
    ASSERT_TRUE(srv.start(err)) << err;
    std::vector<float> chw(3 * 32 * 32, 0.f);
    auto bad = client_cfg(path);
    bad.model.path = "/models/boom.onnx";
    RemoteInferClient b(bad);
    EXPECT_FALSE(b.infer(chw.data(), lb_for(32), 0.5f, {}).has_value());
    RemoteInferClient ok(client_cfg(path));
    EXPECT_TRUE(ok.infer(chw.data(), lb_for(32), 0.5f, {}).has_value());
    for (int i = 0; i < 100 && srv.clients() != 1; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(srv.clients(), 1) << "the failed session was counted out";
    srv.stop();
}

TEST(InferRemote, InflightAndCompletedTrackTheEngine) {
    const std::string path = sock_path("inflight");
    std::atomic<bool> hold{true};
    InferServer srv(server_cfg(path), accept_models(),
                    [&](const ModelRef&, const float*, const Letterbox&, float, const std::vector<int>&) {
                        while (hold.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
                        return std::vector<Box>{};
                    });
    std::string err;
    ASSERT_TRUE(srv.start(err)) << err;
    auto cfg = client_cfg(path);
    cfg.timeout_ms = 2000;
    std::thread t([&] {
        RemoteInferClient cli(cfg);
        std::vector<float> chw(3 * 32 * 32, 0.f);
        cli.infer(chw.data(), lb_for(32), 0.5f, {});
    });
    for (int i = 0; i < 200 && srv.inflight() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT_EQ(srv.inflight(), 1u) << "a wedged engine call stays visible to the watchdog";
    EXPECT_EQ(srv.completed(), 0u);
    hold.store(false);
    t.join();
    EXPECT_EQ(srv.inflight(), 0u);
    EXPECT_EQ(srv.completed(), 1u);
    srv.stop();
}

TEST(InferRemote, SubmitsLandInTheAllocatorsBufferWhichIsFreedAfter) {
    const std::string path = sock_path("rx");
    std::atomic<int> allocs{0}, frees{0};
    std::atomic<uintptr_t> lo{0}, hi{0};
    std::atomic<bool> inside{false};
    auto cfg = server_cfg(path);
    cfg.host_alloc = [&](size_t n) -> void* {
        void* p = std::malloc(n);
        lo = reinterpret_cast<uintptr_t>(p);
        hi = lo + n;
        ++allocs;
        return p;
    };
    cfg.host_free = [&](void* p) { ++frees; std::free(p); };
    InferServer srv(cfg, accept_models(),
                    [&](const ModelRef& model, const float* chw, const Letterbox&, float, const std::vector<int>&) {
                        const auto a = reinterpret_cast<uintptr_t>(chw);
                        inside = a >= lo && a + static_cast<size_t>(3) * model.net * model.net * sizeof(float) <= hi;
                        Box b;
                        b.x = chw[0];
                        return std::vector<Box>{b};
                    });
    std::string err;
    ASSERT_TRUE(srv.start(err)) << err;
    {
        RemoteInferClient cli(client_cfg(path));
        std::vector<float> chw(3 * 32 * 32, 0.f);
        chw[0] = 4.25f;
        for (int i = 0; i < 3; ++i) {
            auto b = cli.infer(chw.data(), lb_for(32), 0.5f, {1, 2, 3});
            ASSERT_TRUE(b.has_value());
            EXPECT_FLOAT_EQ((*b)[0].x, 4.25f);
        }
        EXPECT_TRUE(inside.load()) << "the engine got the tensor in place, not a copy";
        EXPECT_EQ(allocs.load(), 1) << "one buffer per session, not per submit";
    }
    for (int i = 0; i < 100 && frees.load() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(frees.load(), 1) << "the buffer goes with the session";
    srv.stop();
}
