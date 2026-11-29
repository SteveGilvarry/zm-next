#include "infer_remote.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <thread>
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
    return [](const std::string&, int net, const float* chw, const Letterbox& lb, float conf,
              const std::vector<int>& allow) {
        Box b;
        b.x = chw[0];
        b.y = chw[static_cast<size_t>(3) * net * net - 1];
        b.w = static_cast<float>(lb.src_w);
        b.h = static_cast<float>(lb.pad_y);
        b.confidence = conf;
        b.class_id = allow.empty() ? -1 : allow.back();
        return std::vector<Box>{b};
    };
}

InferServer::LoadFn accept_models(std::atomic<int>* loads = nullptr) {
    return [loads](const std::string& model, int, std::string& err) {
        if (loads) ++*loads;
        if (model == "/missing.onnx") { err = "no such model"; return false; }
        return true;
    };
}

RemoteInferClient::Config client_cfg(const std::string& path, int net = 32) {
    RemoteInferClient::Config c;
    c.endpoint = path; c.model_path = "/models/yolo.onnx"; c.net = net;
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
                    [&](const std::string&, int, const float*, const Letterbox&, float, const std::vector<int>&) {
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
                    [&](const std::string&, int, const float*, const Letterbox&, float, const std::vector<int>&) {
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
    cfg2.model_path = "/missing.onnx";
    cfg2.on_state = [&](bool, const std::string& w) { why = w; };
    RemoteInferClient cli2(cfg2);
    EXPECT_FALSE(cli2.infer(chw.data(), lb_for(32), 0.5f, {}).has_value());
    EXPECT_NE(why.find("no such model"), std::string::npos) << why;
    srv2.stop();
}
