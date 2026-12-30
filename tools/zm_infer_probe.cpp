// zm_infer_probe: drive a running zm-infer daemon the way workers do, to check
// it end to end (load, batching, timeouts) without cameras.
//
//   zm_infer_probe --socket <path> --model <abs path.onnx> [--format auto]
//                  [--net 640] [--clients 4] [--requests 50] [--timeout-ms 2000]
//
// Each client registers the model and submits a mid-grey tensor (letterbox of a
// 1920x1080 frame) `requests` times. Prints, per run, how many requests got an
// answer, how many were dropped, and the round-trip latency the clients saw.
// Exit 0 when every request was answered, 1 otherwise, 64 on bad arguments.

#include "infer_remote.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

int main(int argc, char** argv) {
    std::string socket, model, format;
    int net = 640, clients = 4, requests = 50, timeoutMs = 2000;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string a = argv[i];
        const char* v = argv[i + 1];
        if (a == "--socket") socket = v;
        else if (a == "--model") model = v;
        else if (a == "--format") format = v;
        else if (a == "--net") net = std::atoi(v);
        else if (a == "--clients") clients = std::max(1, std::atoi(v));
        else if (a == "--requests") requests = std::max(1, std::atoi(v));
        else if (a == "--timeout-ms") timeoutMs = std::max(1, std::atoi(v));
        else { std::fprintf(stderr, "unknown argument %s\n", a.c_str()); return 64; }
    }
    if (socket.empty() || model.empty()) {
        std::fprintf(stderr, "usage: %s --socket <path> --model <abs path.onnx> [--format auto] [--net 640] "
                             "[--clients 4] [--requests 50] [--timeout-ms 2000]\n", argv[0]);
        return 64;
    }

    std::atomic<int> answered{0}, dropped{0};
    std::mutex mu;
    std::vector<double> rtt;  // ms, answered requests only
    std::string lastReason;
    std::vector<std::thread> threads;
    for (int c = 0; c < clients; ++c)
        threads.emplace_back([&] {
            zm::infer::RemoteInferClient::Config cfg;
            cfg.endpoint = socket; cfg.model = {model, net, format}; cfg.timeout_ms = timeoutMs;
            cfg.on_state = [&](bool up, const std::string& why) {
                if (!up) { std::lock_guard<std::mutex> lk(mu); lastReason = why; }
            };
            zm::infer::RemoteInferClient cli(cfg);
            std::vector<float> chw(static_cast<size_t>(3) * net * net, 114.f / 255.f);
            zm::infer::Letterbox lb;
            lb.net = net; lb.src_w = 1920; lb.src_h = 1080;
            lb.scale = static_cast<float>(net) / 1920.f;
            lb.pad_x = 0; lb.pad_y = (net - static_cast<int>(1080 * lb.scale)) / 2;
            for (int r = 0; r < requests; ++r) {
                const auto t0 = std::chrono::steady_clock::now();
                auto boxes = cli.infer(chw.data(), lb, 0.25f, {});
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                if (boxes) {
                    ++answered;
                    std::lock_guard<std::mutex> lk(mu);
                    rtt.push_back(ms);
                } else {
                    ++dropped;
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
            }
        });
    for (auto& t : threads) t.join();

    std::sort(rtt.begin(), rtt.end());
    auto pct = [&](double p) { return rtt.empty() ? 0.0 : rtt[static_cast<size_t>(p * (rtt.size() - 1))]; };
    std::printf("answered=%d dropped=%d rtt_ms(p50/p99/max)=%.2f/%.2f/%.2f\n", answered.load(), dropped.load(),
                pct(0.5), pct(0.99), rtt.empty() ? 0.0 : rtt.back());
    if (!lastReason.empty()) std::printf("last failure: %s\n", lastReason.c_str());
    return dropped.load() == 0 ? 0 : 1;
}
