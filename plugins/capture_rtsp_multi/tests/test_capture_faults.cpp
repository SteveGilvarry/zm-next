// test_capture_faults.cpp - the real capture plugin against a camera that goes
// silent, drops the connection, or never answers.
#include "fake_camera.hpp"
#include "zm/dl_compat.hpp"
#include "zm_plugin.h"

#include <functional>
#include <gtest/gtest.h>
#include <map>
#include <nlohmann/json.hpp>

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace {

double seconds_since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

class Capture {
public:
    explicit Capture(const json& cfg) {
        const std::string lib = std::string(TEST_CMAKE_BINARY_DIR) +
                                "/plugins/capture_rtsp_multi/capture_rtsp_multi" + ZM_PLUGIN_EXT;
        handle_ = zm_dlopen(lib.c_str());
        EXPECT_NE(handle_, nullptr) << zm_dlerror();
        if (!handle_) return;
        reinterpret_cast<void (*)(zm_plugin_t*)>(zm_dlsym(handle_, "zm_plugin_init"))(&plugin_);
        host_.log = [](void* c, zm_log_level_t, const char* m) {
            auto* self = static_cast<Capture*>(c);
            std::lock_guard<std::mutex> lk(self->mtx_);
            self->log_ += std::string(m) + "\n";
        };
        host_.publish_evt = [](void* c, const char* j) {
            auto* self = static_cast<Capture*>(c);
            std::lock_guard<std::mutex> lk(self->mtx_);
            const json e = json::parse(j);
            self->events_.push_back(e.value("type", std::string()));
            if (self->events_.back() == "capture_failed") self->longest_wait_before_loss_ = self->longest_wait_;
            if (e.value("event", std::string()) == "StreamConnected") self->next_is_first_ = true;
            if (e.value("event", std::string()) == "StreamMetadata") self->streams_ = e.value("streams", 0);
        };
        host_.on_frame = [](void* c, const void* buf, size_t size) {
            auto* self = static_cast<Capture*>(c);
            std::lock_guard<std::mutex> lk(self->mtx_);
            const auto now = Clock::now();
            const auto* bytes = static_cast<const uint8_t*>(buf);
            if (self->next_is_first_) self->first_frames_.emplace_back(bytes + sizeof(zm_frame_hdr_t), bytes + size);
            self->next_is_first_ = false;
            if (!self->pts_.empty())
                self->longest_wait_ = std::max(self->longest_wait_, std::chrono::duration<double>(now - self->last_frame_).count());
            self->last_frame_ = now;
            const auto* hdr = static_cast<const zm_frame_hdr_t*>(buf);
            self->pts_.push_back(static_cast<int64_t>(hdr->pts_usec));
            self->began_.emplace(hdr->stream_id, Began{now, static_cast<int64_t>(hdr->pts_usec)});
        };
        EXPECT_EQ(plugin_.start(&plugin_, &host_, this, cfg.dump().c_str()), 0);
        started_ = true;
    }
    ~Capture() {
        stop();
        if (handle_) zm_dlclose(handle_);
    }
    void stop() {
        if (started_) plugin_.stop(&plugin_);
        started_ = false;
    }
    std::vector<int64_t> pts() { std::lock_guard<std::mutex> lk(mtx_); return pts_; }
    // The first frame of each stream: when it came out, and the time it carries.
    struct Began { Clock::time_point at; int64_t pts; };
    std::map<uint32_t, Began> began() { std::lock_guard<std::mutex> lk(mtx_); return began_; }
    // The first frame that came out of each connection.
    std::vector<std::vector<uint8_t>> first_frames() { std::lock_guard<std::mutex> lk(mtx_); return first_frames_; }
    // Between two frames, in seconds, up to when the camera was reported lost. The
    // reconnect is immediate, so its frames may be here before a test looks.
    double longest_wait_before_loss() { std::lock_guard<std::mutex> lk(mtx_); return longest_wait_before_loss_; }
    // How many streams the camera is said to send.
    int streams() { std::lock_guard<std::mutex> lk(mtx_); return streams_; }
    std::string log() { std::lock_guard<std::mutex> lk(mtx_); return log_; }
    bool saw(const std::string& type) {
        std::lock_guard<std::mutex> lk(mtx_);
        return std::find(events_.begin(), events_.end(), type) != events_.end();
    }

private:
    void* handle_ = nullptr;
    zm_plugin_t plugin_{};
    zm_host_api_t host_{};
    bool started_ = false;
    std::mutex mtx_;
    std::vector<std::string> events_;
    std::vector<int64_t> pts_;
    std::map<uint32_t, Began> began_;
    bool next_is_first_ = false;
    int streams_ = 0;
    std::vector<std::vector<uint8_t>> first_frames_;
    Clock::time_point last_frame_;
    double longest_wait_ = 0;
    double longest_wait_before_loss_ = 0;
    std::string log_;
};

bool wait_for(double seconds, const std::function<bool()>& done) {
    const auto begin = Clock::now();
    while (!done()) {
        if (seconds_since(begin) > seconds) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

}  // namespace

TEST(CaptureFaults, CameraThatNeverAnswersIsReported) {
    FakeCamera cam({{/*answer=*/false}});
    Capture cap({{"url", cam.url()}, {"read_timeout_ms", 500}});
    EXPECT_TRUE(wait_for(4, [&] { return cap.saw("connection_failed"); }));
}

TEST(CaptureFaults, CameraThatGoesSilentIsReconnected) {
    FakeCamera cam({{true, 60, FakeCamera::Then::Freeze}, {}});
    Capture cap({{"url", cam.url()}, {"read_timeout_ms", 1000}});
    EXPECT_TRUE(wait_for(8, [&] { return cap.saw("capture_failed"); }));
    // Nothing FFmpeg still held may come out after the silence as a live picture.
    EXPECT_LT(cap.longest_wait_before_loss(), 0.5);
    EXPECT_TRUE(wait_for(8, [&] { return cap.saw("capture_resumed"); }));
    EXPECT_TRUE(wait_for(8, [&] { return cap.pts().size() > 80; }));
}

// A camera opens with a keyframe, and the next may be 5 s away. Without the first
// one nothing can be recorded until then.
TEST(CaptureFaults, EveryConnectionStartsWithTheCamerasFirstFrame) {
    FakeCamera cam({{true, 60, FakeCamera::Then::Close}, {}});
    Capture cap({{"url", cam.url()}});
    ASSERT_TRUE(wait_for(12, [&] { return cap.first_frames().size() == 2; }));
    for (const auto& first : cap.first_frames()) EXPECT_TRUE(first == cam.first_frame());
}

// Which stream to decode and record depends on it, so a stream that can't connect
// counts too.
TEST(CaptureFaults, MetadataSaysHowManyStreamsTheCameraSends) {
    FakeCamera cam({{}}), silent({{/*answer=*/false}});
    Capture cap({{"streams", {{{"stream_id", 0}, {"url", cam.url()}},
                              {{"stream_id", 1}, {"url", silent.url()}, {"read_timeout_ms", 200}}}}});
    ASSERT_TRUE(wait_for(8, [&] { return !cap.pts().empty(); }));
    EXPECT_EQ(cap.streams(), 2);
}

TEST(CaptureFaults, TimeRunsOnAcrossAReconnect) {
    FakeCamera cam({{true, 60, FakeCamera::Then::Close}, {true, 1 << 30, FakeCamera::Then::Close, /*wait_ms=*/1000}});
    Capture cap({{"url", cam.url()}});
    ASSERT_TRUE(wait_for(12, [&] { return cap.pts().size() > 100; }));
    const auto pts = cap.pts();
    int64_t largest = 0;
    for (size_t i = 1; i < pts.size(); ++i) {
        EXPECT_GT(pts[i], pts[i - 1]) << "frame " << i;
        largest = std::max(largest, pts[i] - pts[i - 1]);
    }
    EXPECT_GT(largest, 950000) << "the 1 s outage should show";
    EXPECT_LT(largest, 5000000);
    EXPECT_EQ(cam.connections(), 2) << "the first reconnect should work";
}

// The camera refuses the second session at first. What happens at one moment must
// carry one time on both streams, or a sound can't be matched with a person.
TEST(CaptureFaults, StreamsThatConnectApartShareOneTime) {
    FakeCamera cam({{}}), late({{/*answer=*/false}, {/*answer=*/false}, {}});
    Capture cap({{"streams", {{{"stream_id", 0}, {"url", cam.url()}},
                              {{"stream_id", 1}, {"url", late.url()}, {"read_timeout_ms", 500}}}}});
    ASSERT_TRUE(wait_for(20, [&] { return cap.began().size() == 2; })) << cap.log();
    const auto began = cap.began();
    const double apart = std::chrono::duration<double>(began.at(1).at - began.at(0).at).count();
    ASSERT_GT(apart, 2.0);
    EXPECT_NEAR((began.at(1).pts - began.at(0).pts) / 1e6, apart, 0.5);
}

TEST(CaptureFaults, StopDoesNotWaitForASilentCamera) {
    FakeCamera cam({{true, 60, FakeCamera::Then::Freeze}});
    Capture cap({{"url", cam.url()}});   // default 10 s read timeout
    ASSERT_TRUE(wait_for(8, [&] { return cap.pts().size() >= 55; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));   // the last frames are out; it is silent now
    const auto begin = Clock::now();
    cap.stop();
    EXPECT_LT(seconds_since(begin), 2.0);
}

// A second configure soon after the first stops capture mid-connect. That is not
// the camera failing, and nothing would report it restored.
TEST(CaptureFaults, StopWhileConnectingIsNotAFailure) {
    FakeCamera cam({{/*answer=*/false}});
    Capture cap({{"url", cam.url()}});   // default 10 s read timeout
    ASSERT_TRUE(wait_for(8, [&] { return cam.connections() == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));   // it now waits for the camera's answer
    cap.stop();
    EXPECT_FALSE(cap.saw("connection_failed")) << cap.log();
}

// Cameras allow few sessions, and keep one nobody ended until it times out.
TEST(CaptureFaults, StopEndsTheCameraSession) {
    FakeCamera cam({{}});
    Capture cap({{"url", cam.url()}});
    ASSERT_TRUE(wait_for(8, [&] { return !cap.pts().empty(); }));
    cap.stop();
    EXPECT_TRUE(wait_for(2, [&] { return cam.teardowns() == 1; }));
}

TEST(CaptureFaults, RetriesForeverByDefault) {
    FakeCamera cam({{false}});
    Capture cap({{"url", cam.url()}, {"read_timeout_ms", 200}});
    EXPECT_NE(cap.log().find("retries: -1"), std::string::npos) << cap.log();
}
