// With gpu_output, a surface must be finished when the plugin hands it over.
// NVDEC writes its output asynchronously on FFmpeg's CUDA stream, in FFmpeg's own
// context, so consumers cannot see or wait for that work: one that reads a surface
// too early gets the previous picture held by the same pooled memory.
//
// The race is timing dependent, so the test forces it: it parks FFmpeg's stream
// before each packet, so the surface is still pending unless the plugin waits.
#include <gtest/gtest.h>

#include "zm_plugin.h"
#include "zm/dl_compat.hpp"

#include <cuda.h>
extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_cuda.h>
}

#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Seen {
    AVCUDADeviceContext* cu = nullptr;
    int surfaces = 0, unfinished = 0;
};

void onSurface(void* vc, const void* buf, size_t size) {
    auto* seen = static_cast<Seen*>(vc);
    const auto* hdr = static_cast<const zm_frame_hdr_t*>(buf);
    if (hdr->hw_type != ZM_HW_CUDA || size < sizeof(zm_frame_hdr_t) + sizeof(zm_gpu_frame_t)) return;
    zm_gpu_frame_t g;
    std::memcpy(&g, static_cast<const uint8_t*>(buf) + sizeof(zm_frame_hdr_t), sizeof(g));
    auto* dev = reinterpret_cast<AVHWDeviceContext*>(reinterpret_cast<AVBufferRef*>(g.device_ctx)->data);
    seen->cu = static_cast<AVCUDADeviceContext*>(dev->hwctx);
    seen->surfaces++;
    ASSERT_EQ(cuCtxPushCurrent(seen->cu->cuda_ctx), CUDA_SUCCESS);
    if (cuStreamQuery(seen->cu->stream) == CUDA_ERROR_NOT_READY) seen->unfinished++;
    cuCtxPopCurrent(nullptr);
}

void stallDecoder(AVCUDADeviceContext* cu) {
    ASSERT_EQ(cuCtxPushCurrent(cu->cuda_ctx), CUDA_SUCCESS);
    ASSERT_EQ(cuLaunchHostFunc(cu->stream, [](void*) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }, nullptr), CUDA_SUCCESS);
    cuCtxPopCurrent(nullptr);
}

}  // namespace

TEST(DecodeFfmpegCuda, SurfaceIsFinishedWhenHandedOver) {
    int n = 0;
    if (cuInit(0) != CUDA_SUCCESS || cuDeviceGetCount(&n) != CUDA_SUCCESS || n == 0)
        GTEST_SKIP() << "no CUDA device";

    std::ifstream f(TEST_DATA_DIR "/packet.h264", std::ios::binary);   // one 4K IDR picture
    const std::vector<uint8_t> picture((std::istreambuf_iterator<char>(f)), {});
    ASSERT_FALSE(picture.empty());

    const std::string so = std::string(TEST_CMAKE_BINARY_DIR "/plugins/decode_ffmpeg/decode_ffmpeg") + ZM_PLUGIN_EXT;
    void* handle = zm_dlopen(so.c_str());
    ASSERT_NE(handle, nullptr) << zm_dlerror();
    zm_plugin_t plugin{};
    reinterpret_cast<void (*)(zm_plugin_t*)>(zm_dlsym(handle, "zm_plugin_init"))(&plugin);

    Seen seen;
    zm_host_api_t host{};
    host.log = [](void*, zm_log_level_t, const char* m) { printf("%s\n", m); };
    host.on_frame = onSurface;
    ASSERT_EQ(plugin.start(&plugin, &host, &seen,
                           R"({"hwaccel":"cuda","gpu_output":true,"codec":"h264","scale":"orig"})"), 0);

    std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + picture.size());
    zm_frame_hdr_t hdr{};
    hdr.hw_type = ZM_FRAME_COMPRESSED;
    hdr.bytes = static_cast<uint32_t>(picture.size());
    std::memcpy(buf.data() + sizeof(hdr), picture.data(), picture.size());
    int stalled = 0;
    for (int i = 0; i < 12; ++i) {
        hdr.pts_usec = 40000ull * i;
        std::memcpy(buf.data(), &hdr, sizeof(hdr));
        if (seen.cu) { stallDecoder(seen.cu); ++stalled; }
        plugin.on_frame(&plugin, buf.data(), buf.size());
    }
    EXPECT_GT(stalled, 5) << "too few surfaces came out to test anything";
    EXPECT_EQ(seen.unfinished, 0) << "of " << seen.surfaces << " surfaces";
    plugin.stop(&plugin);
    zm_dlclose(handle);
}
