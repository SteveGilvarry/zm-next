// zm-infer: the per-GPU shared inference daemon. It holds the only CUDA context
// and ONNX Runtime session(s) on its GPU; zm-core workers send it preprocessed
// tensors over a Unix socket (plugins/detect_onnx/infer_remote.hpp) and get
// boxes back, so a camera costs a decode context instead of a whole session.
// zm-api starts one per GPU, before the workers, as
//   zm-infer --gpu <n> --socket <path>
// with CUDA_VISIBLE_DEVICES set to that GPU.
//
// Exit codes match zm-core: 0 stopped, 64 usage, 69 socket unusable (or another
// zm-infer already serves it), 70 internal (including an inference failure: CUDA
// errors are sticky, so the daemon exits for a clean restart and workers drop
// detections until it is back, and the watchdog below).

#include "infer_remote.hpp"
#include "detect_engine.hpp"

#include <cuda_runtime.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

std::atomic<bool> g_stop{false};
std::atomic<bool> g_failed{false};

extern "C" void on_signal(int sig) {
    if (sig != SIGHUP) g_stop.store(true);
}

bool numeric(const std::string& s) { return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos; }

void usage(const char* prog) {
    std::cout << "Usage: " << prog << " --gpu <n> --socket <path> [options]\n"
                 "  --allow-uid <uid>    Also serve this uid (repeatable). Default: this process's uid only.\n"
                 "  --max-batch <n>      Tensors per batched run (default 1). More only pays when batches stay\n"
                 "                       full: runs are slow while the batch size keeps changing.\n"
                 "  --max-wait-us <n>    Wait this long for a batch to fill (default 0: run what is queued).\n"
                 "  --watchdog-sec <n>   Exit when inference has been in flight this long with nothing\n"
                 "                       finishing (default 20; 0 turns it off).\n";
}

}  // namespace

int main(int argc, char** argv) {
    int gpu = -1, maxBatch = 1, maxWaitUs = 0, watchdogSec = 20;
    std::string socketPath;
    std::vector<uint32_t> uids;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool has = i + 1 < argc;
        if (a == "--gpu" && has && numeric(argv[i + 1])) gpu = std::atoi(argv[++i]);
        else if (a == "--socket" && has) socketPath = argv[++i];
        else if (a == "--allow-uid" && has && numeric(argv[i + 1])) uids.push_back(static_cast<uint32_t>(std::stoul(argv[++i])));
        else if (a == "--max-batch" && has && numeric(argv[i + 1])) maxBatch = std::max(1, std::atoi(argv[++i]));
        else if (a == "--max-wait-us" && has && numeric(argv[i + 1])) maxWaitUs = std::atoi(argv[++i]);
        else if (a == "--watchdog-sec" && has && numeric(argv[i + 1])) watchdogSec = std::atoi(argv[++i]);
        else if (a == "-h" || a == "--help") { usage(argv[0]); return 0; }
        else { std::cerr << "unknown or incomplete argument '" << a << "'\n"; usage(argv[0]); return 64; }
    }
    if (gpu < 0 || socketPath.empty()) { usage(argv[0]); return 64; }

    std::signal(SIGTERM, on_signal);
    std::signal(SIGINT, on_signal);
    std::signal(SIGHUP, on_signal);

    // With CUDA_VISIBLE_DEVICES set (as zm-api does) the chosen GPU is device 0.
    const int device = std::getenv("CUDA_VISIBLE_DEVICES") ? 0 : gpu;
    if (cudaSetDevice(device) != cudaSuccess) {
        std::cerr << "[zm-infer] cannot select CUDA device " << device << " (gpu " << gpu << ")\n";
        return 70;
    }
    if (!uids.empty()) uids.push_back(static_cast<uint32_t>(::geteuid()));

    zm::infer::InferServer::Config cfg;
    cfg.socket_path = socketPath;
    cfg.allowed_uids = uids;
    cfg.version = ZM_NEXT_VERSION;
    cfg.gpu = gpu;
    // Each session's receive buffer is pinned, so the engine's copy of a tensor
    // into its batch is DMA straight from where the socket read put it.
    // Optional: when pinning fails (a host-memory limit), say so once and use
    // ordinary memory: slower copies, never a new way for the daemon to fail.
    cfg.host_alloc = [](size_t n) -> void* {
        void* p = nullptr;
        if (cudaHostAlloc(&p, n, cudaHostAllocDefault) == cudaSuccess) return p;
        cudaGetLastError();  // not sticky, but don't leave it for the next check to find
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true))
            std::cerr << "[zm-infer] cannot pin a " << n << "-byte receive buffer; using pageable memory" << std::endl;
        return nullptr;
    };
    cfg.host_free = [](void* p) { cudaFreeHost(p); };
    cfg.on_infer_error = [](const std::string& e) {
        std::cerr << "[zm-infer] inference failed: " << e << "; exiting for a clean restart" << std::endl;
        g_failed.store(true);
    };

    zm::infer::InferServer server(
        cfg,
        [&](const zm::infer::ModelRef& model, std::string& err) {
            try {
                const auto t0 = std::chrono::steady_clock::now();
                const auto& engine = zm::detect::InferenceEngine::get(model, maxBatch, maxWaitUs);
                const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                static std::mutex mu;
                static std::set<zm::infer::ModelRef> announced;
                std::lock_guard<std::mutex> lk(mu);
                if (announced.insert(model).second)  // once per model, not per worker that waited on it
                    std::cout << "[zm-infer] loaded " << model.path << " (" << zm::detect::family_name(engine.model().family)
                              << ", net " << model.net << ", batch sizes 1.." << maxBatch
                              << " warmed) in " << s << " s" << std::endl;
                return true;
            } catch (const std::exception& e) {
                std::cerr << "[zm-infer] cannot load " << model.path << ": " << e.what() << std::endl;
                err = e.what();
                return false;
            }
        },
        [&](const zm::infer::ModelRef& model, const float* chw, const zm::infer::Letterbox& lb, float conf,
            const std::vector<int>& allow) {
            return zm::detect::InferenceEngine::get(model, maxBatch, maxWaitUs).infer_host(chw, lb, conf, allow);
        });

    std::string err;
    if (!server.start(err)) {
        std::cerr << "[zm-infer] " << err << std::endl;
        return 69;
    }
    std::cout << "[zm-infer] gpu " << gpu << " serving " << socketPath << " (max_batch " << maxBatch
              << ", max_wait_us " << maxWaitUs << ")" << std::endl;

    // Watchdog for the gray hang: a Run wedged on the GPU or driver neither
    // returns nor throws. Workers time out and drop detections, but nothing in
    // the daemon notices, and zm-api skips its CPU-time hang check for zm-infer
    // (it sleeps on GPU waits). So: work in flight with no engine call finishing
    // for watchdogSec means exit, and zm-api restarts the daemon with a fresh
    // context. Armed after the first completion, because the first Run of a
    // model also builds its kernels and may legitimately take a long time.
    const int stallLimit = watchdogSec * 5;  // 200 ms ticks
    uint64_t lastDone = 0;
    int stalled = 0;

    uint64_t lastReq = 0;
    int ticks = 0;
    while (!g_stop.load() && !g_failed.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const uint64_t done = server.completed();
        if (server.inflight() == 0 || done != lastDone) {
            stalled = 0;
            lastDone = done;
        } else if (stallLimit > 0 && done > 0 && ++stalled >= stallLimit) {
            std::cerr << "[zm-infer] watchdog: " << server.inflight() << " inference call(s) in flight for "
                      << watchdogSec << " s with none finishing; exiting for a restart" << std::endl;
            std::_Exit(70);
        }
        if (++ticks % 300 == 0 && server.requests() != lastReq) {  // once a minute, when busy
            lastReq = server.requests();
            std::cout << "[zm-infer] clients=" << server.clients() << " requests=" << lastReq
                      << " errors=" << server.errors() << std::endl;
        }
    }
    server.stop();
    // The engine is leaked on purpose (see InferenceEngine::get); skip static
    // destructors so ORT/CUDA teardown can't race the driver at exit.
    std::cout << "[zm-infer] stopped" << std::endl;
    std::_Exit(g_failed.load() ? 70 : 0);
}
