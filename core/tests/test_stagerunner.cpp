#include "zm/StageRunner.hpp"
#include "zm_plugin.h"

#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

using namespace zm;

namespace {
std::atomic<int> g_fast{0};
void fast_on_frame(zm_plugin_t*, const void*, size_t) { g_fast.fetch_add(1); }
void slow_on_frame(zm_plugin_t*, const void*, size_t) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
}
void noop_on_frame(zm_plugin_t*, const void*, size_t) {}

std::vector<uint8_t> frame() { return std::vector<uint8_t>(sizeof(zm_frame_hdr_t) + 8, 0); }
}  // namespace

TEST(StageRunnerTest, ProcessesAllWhenFastEnough) {
    g_fast = 0;
    zm_plugin_t p{};
    p.on_frame = fast_on_frame;
    StageRunner r(&p, /*max_depth=*/128);
    r.start();
    auto f = frame();
    for (int i = 0; i < 50; ++i) r.deliver(f.data(), f.size());
    for (int i = 0; i < 200 && r.processed() < 50; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    r.stop();
    EXPECT_EQ(r.processed(), 50u);
    EXPECT_EQ(r.dropped(), 0u);
}

TEST(StageRunnerTest, SlowStageDropsOldestAndNeverBlocks) {
    zm_plugin_t p{};
    p.on_frame = slow_on_frame;  // 20ms each — far slower than delivery
    StageRunner r(&p, /*max_depth=*/4);
    r.start();
    auto f = frame();
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 100; ++i) r.deliver(f.data(), f.size());
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0).count();
    // 100 deliveries must not block on the slow consumer (would be ~2000ms if it did).
    EXPECT_LT(ms, 300);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    r.stop();
    EXPECT_GT(r.dropped(), 0u);  // backlog beyond depth 4 was dropped
}

TEST(StageRunnerTest, ForwardsToChildStage) {
    g_fast = 0;
    zm_plugin_t child{};
    child.on_frame = fast_on_frame;
    StageRunner childRunner(&child, 64);
    childRunner.start();

    zm_plugin_t parent{};
    parent.on_frame = noop_on_frame;
    StageRunner parentRunner(&parent, 64);
    parentRunner.setChildren({&childRunner});

    auto f = frame();
    parentRunner.forwardToChildren(f.data(), f.size());
    for (int i = 0; i < 200 && childRunner.processed() < 1; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    childRunner.stop();
    EXPECT_EQ(childRunner.processed(), 1u);
}

// Offline, a missed frame is worse than a slow one.
TEST(StageRunnerTest, LosslessStageWaitsAndLosesNothing) {
    zm_plugin_t p{};
    std::atomic<int> seen{0};
    p.instance = &seen;
    p.on_frame = [](zm_plugin_t* self, const void*, size_t) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ++*static_cast<std::atomic<int>*>(self->instance);
    };
    StageRunner r(&p, /*max_depth=*/2);
    r.setLossless();
    r.start();
    auto f = frame();
    for (int i = 0; i < 100; ++i) r.deliver(f.data(), f.size());
    r.finish();   // works off the queue before it stops
    EXPECT_EQ(seen, 100);
    EXPECT_EQ(r.dropped(), 0u);
}

TEST(StageRunnerTest, StoppingALosslessStageReleasesTheCaller) {
    zm_plugin_t p{};
    p.on_frame = slow_on_frame;
    StageRunner r(&p, /*max_depth=*/1);
    r.setLossless();
    r.start();
    std::atomic<bool> done{false};
    std::thread caller([&] {
        auto f = frame();
        for (int i = 0; i < 1000; ++i) r.deliver(f.data(), f.size());
        done = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    r.stop();
    for (int i = 0; i < 400 && !done; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT_TRUE(done);
    caller.join();
}

// A stage held at its first frame until released, then recording what it gets.
namespace {
struct Held {
    std::atomic<bool> open{false};
    std::mutex mutex;
    std::vector<zm_frame_hdr_t> got;
};
void held_on_frame(zm_plugin_t* p, const void* buf, size_t) {
    auto* h = static_cast<Held*>(p->instance);
    while (!h->open) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    std::lock_guard<std::mutex> lock(h->mutex);
    h->got.push_back(*static_cast<const zm_frame_hdr_t*>(buf));
}
void send(StageRunner& r, uint32_t type, bool key, int64_t n, size_t bytes = 100) {
    std::vector<uint8_t> f(sizeof(zm_frame_hdr_t) + bytes);
    zm_frame_hdr_t h{};
    h.hw_type = type;
    h.bytes = static_cast<uint32_t>(bytes);
    h.flags = key ? 1u : 0u;
    h.pts_usec = static_cast<uint64_t>(n);
    std::memcpy(f.data(), &h, sizeof(h));
    r.deliver(f.data(), f.size());
}
std::vector<zm_frame_hdr_t> drain(StageRunner& r, Held& h, uint64_t sent) {
    h.open = true;
    for (int i = 0; i < 400 && r.processed() + r.dropped() < sent; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    r.stop();
    return h.got;
}
}  // namespace

// zm-api gives the detector a queue of 2. One missing packet spoils every
// picture up to the next keyframe, so a hiccup must not cost any.
TEST(StageRunnerTest, ShortBurstOfCompressedVideoIsKept) {
    Held h;
    zm_plugin_t p{};
    p.instance = &h;
    p.on_frame = held_on_frame;
    StageRunner r(&p, /*max_depth=*/2);
    r.start();
    for (int n = 0; n < 50; ++n) send(r, ZM_FRAME_COMPRESSED, n % 25 == 0, n);
    EXPECT_EQ(drain(r, h, 50).size(), 50u);
    EXPECT_EQ(r.dropped(), 0u);
}

TEST(StageRunnerTest, OverflowNeverLeavesAHoleInsideAGroup) {
    Held h;
    zm_plugin_t p{};
    p.instance = &h;
    p.on_frame = held_on_frame;
    StageRunner r(&p, /*max_depth=*/2);
    r.start();
    for (int n = 0; n < 400; ++n) {
        send(r, ZM_FRAME_COMPRESSED, n % 25 == 0, n);
        if (n == 200) { h.open = true; std::this_thread::sleep_for(std::chrono::milliseconds(30)); h.open = false; }
    }
    const auto got = drain(r, h, 400);
    EXPECT_GT(r.dropped(), 0u);
    EXPECT_GT(got.size(), 50u);
    for (size_t i = 1; i < got.size(); ++i)
        EXPECT_TRUE((got[i].flags & 1u) || got[i].pts_usec == got[i - 1].pts_usec + 1)
            << "frame " << got[i].pts_usec << " follows " << got[i - 1].pts_usec;
}

TEST(StageRunnerTest, CompressedBacklogIsBoundedInBytes) {
    Held h;
    zm_plugin_t p{};
    p.instance = &h;
    p.on_frame = held_on_frame;
    StageRunner r(&p, /*max_depth=*/2);
    r.start();
    for (int n = 0; n < 60; ++n) send(r, ZM_FRAME_COMPRESSED, true, n, 1024 * 1024);
    EXPECT_GE(r.dropped(), 40u);   // 60 MB offered, about 16 kept
    drain(r, h, 60);
}

TEST(StageRunnerTest, SoundSurvivesAVideoOverflow) {
    Held h;
    zm_plugin_t p{};
    p.instance = &h;
    p.on_frame = held_on_frame;
    StageRunner r(&p, /*max_depth=*/64);
    r.start();
    for (int n = 0; n < 200; ++n) send(r, n % 5 == 4 ? ZM_FRAME_COMPRESSED_AUDIO : ZM_FRAME_COMPRESSED, n % 25 == 0, n);
    size_t sound = 0;
    for (const auto& f : drain(r, h, 200)) sound += f.hw_type == ZM_FRAME_COMPRESSED_AUDIO;
    EXPECT_EQ(sound, 40u);
}

// stop() used to clear the running flag without the queue lock. A stage thread that
// had just seen "still running, nothing queued" then went to sleep after the wake-up
// was sent, and stop() waited on it for ever. An optimised build hit that within a
// few hundred rounds; a debug build needs tens of thousands, so there this test
// catches it only some of the time.
TEST(StageRunnerTest, StopNeverMissesAThreadAboutToSleep) {
    constexpr long kRounds = 20000;
    std::atomic<long> done{0};
    std::thread watchdog([&] {   // a stuck join can't be undone: say so and leave
        long last = -1;
        for (int quiet = 0; done.load() < kRounds; ) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const long now = done.load();
            quiet = now == last ? quiet + 1 : 0;
            last = now;
            if (quiet < 200) continue;
            std::fprintf(stderr, "StageRunner::stop() never returned (round %ld)\n", now);
            std::fflush(stderr);
            std::_Exit(1);
        }
    });
    const auto f = frame();
    for (long i = 0; i < kRounds; ++i) {
        zm_plugin_t p{};
        p.on_frame = noop_on_frame;
        StageRunner r(&p, /*max_depth=*/2);
        r.start();
        r.deliver(f.data(), f.size());
        while (r.processed() < 1) {}   // no yield: stop() must land as the thread loops round
        r.stop();
        done = i + 1;
    }
    watchdog.join();
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
