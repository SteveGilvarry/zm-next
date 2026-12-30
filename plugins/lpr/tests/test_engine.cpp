// The whole reader with stand-in models: tracked boxes and frames in, events out.
#include "../engine.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <thread>

using namespace zm::lpr;
using nlohmann::json;

namespace {
constexpr uint64_t kFrame = 40000;   // 25 fps

// Finds the plates it is told about, when they are wholly inside the crop.
struct FakeModels : PlateModels {
    std::vector<Box> plates;   // in the frame
    std::string text = "ABC123";
    float sure = .95f;
    bool broken = false;
    int finds = 0, reads = 0;
    RgbImage last_crop;

    std::vector<FoundPlate> find(const RgbImage& c, float) override {
        ++finds;
        if (broken) throw std::runtime_error("broken");
        last_crop = c;
        std::vector<FoundPlate> out;
        for (const auto& p : plates)
            if (p.x >= c.x && p.y >= c.y && p.x + p.w <= c.x + c.w && p.y + p.h <= c.y + c.h)
                out.push_back({{p.x - c.x, p.y - c.y, p.w, p.h}, .9f});
        return out;
    }
    PlateProbs read(const RgbImage&) override {
        ++reads;
        PlateProbs r{10, 37, std::vector<float>(370, (1 - sure) / 36)};
        for (int s = 0; s < 10; ++s) {
            const char c = s < static_cast<int>(text.size()) ? text[s] : '_';
            r.p[s * 37 + (c == '_' ? 36 : c <= '9' ? c - '0' : c - 'A' + 10)] = sure;
        }
        return r;
    }
};

struct Car { int track; Box box; std::string label = "car"; };

int jpeg_width(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    const std::string d{std::istreambuf_iterator<char>(in), {}};
    const auto byte = [&](size_t i) { return static_cast<uint8_t>(d.at(i)); };
    size_t i = 2;
    while (byte(i + 1) < 0xC0 || byte(i + 1) > 0xC2) i += 2 + byte(i + 2) * 256 + byte(i + 3);   // up to the frame header
    return byte(i + 7) * 256 + byte(i + 8);
}

class LprEngine : public ::testing::Test {
protected:
    void make(EngineConfig cfg = {}, PassLog* log = nullptr, int wait_ms = 0) {
        cfg.box_wait = std::chrono::milliseconds(wait_ms);   // boxes come first here, unless a test says otherwise
        engine = std::make_unique<Engine>(cfg, models, log, EngineOut{
            [this](const json& e) { events.push_back(e); }, [this](const std::string& w) { warnings.push_back(w); }});
    }
    void size(int w, int h) {
        fw = w;
        fh = h;
        px.assign(static_cast<size_t>(w) * h * 3, 100);
    }
    void tracked(const std::vector<Car>& cars, int w = 0, int h = 0) {
        json dets = json::array();
        for (const auto& c : cars)
            dets.push_back({{"label", c.label}, {"confidence", .9}, {"track_id", c.track},
                            {"bbox", {c.box.x, c.box.y, c.box.w, c.box.h}}});
        engine->on_tracked({{"type", "tracked_detection"}, {"stream_id", 0}, {"pts_usec", pts},
                            {"frame_w", w ? w : fw}, {"frame_h", h ? h : fh}, {"detections", dets}});
    }
    void frame() {
        engine->on_frame(0, pts, {px.data(), fw, fh, false});
        pts += kFrame;
    }
    void empty_frames(int n) {
        models.plates.clear();
        while (n--) frame();
    }
    // One car crossing, its plate in the middle of its lower half.
    void drive(int track, int frames, float x = 100, float step = 15, float plate_w = 50) {
        while (frames--) {
            const Box b{x, 200, 300, 200};
            models.plates = {{x + 150 - plate_w / 2, 320, plate_w, plate_w * .4f}};
            tracked({{track, b}});
            frame();
            x += step;
        }
    }
    std::vector<json> of(const char* type) const {
        std::vector<json> out;
        for (const auto& e : events)
            if (e["type"] == type) out.push_back(e);
        return out;
    }

    FakeModels models;
    std::vector<json> events;
    std::vector<std::string> warnings;
    std::unique_ptr<Engine> engine;
    std::vector<uint8_t> px;
    int fw = 0, fh = 0;
    uint64_t pts = 5000000;

    void SetUp() override { size(1280, 720); }
};
}  // namespace

TEST_F(LprEngine, OnePassPerCar) {
    make({false, {}, {"abc-123"}});
    drive(7, 30);
    ASSERT_EQ(of("plate_read").size(), 1u);
    EXPECT_TRUE(of("plate_pass").empty());
    empty_frames(80);
    ASSERT_EQ(of("plate_pass").size(), 1u);

    const json read = of("plate_read")[0], pass = of("plate_pass")[0];
    for (const json& e : {read, pass}) {
        EXPECT_EQ(e["plate"], "ABC123");
        EXPECT_EQ(e["result"], "confident");
        EXPECT_EQ(e["track_id"], 7);
        EXPECT_EQ(e["label"], "car");
        EXPECT_EQ(e["stream_id"], 0);
        EXPECT_EQ(e["watchlisted"], true);
        EXPECT_GT(e["confidence"].get<double>(), .8);
        EXPECT_GE(e["views"].get<int>(), 3);
    }
    EXPECT_EQ(read["visit"], pass["visit"]);
    EXPECT_EQ(pass["direction"], "right");
    EXPECT_EQ(pass["plate_px"], 50);
    EXPECT_EQ(pass["first_pts_usec"], 5000000);
    EXPECT_EQ(pass["pts_usec"], 5000000 + 29 * kFrame);

    const auto frames = of("lpr");
    ASSERT_EQ(frames.size(), 30u);
    const json p = frames.back()["plates"][0];
    EXPECT_EQ(p["bbox"], json({660, 320, 50, 20}));
    EXPECT_EQ(p["text"], "ABC123");
    EXPECT_EQ(p["track_id"], 7);
    EXPECT_EQ(p["visit"], pass["visit"]);
    EXPECT_EQ(frames.back()["frame_w"], 1280);
    EXPECT_EQ(frames.back()["frame_h"], 720);
    EXPECT_FALSE(frames.front()["plates"][0].contains("text"));
}

TEST_F(LprEngine, UnreadPlateStillListed) {
    models.text = "";
    make();
    drive(7, 30);
    empty_frames(80);
    EXPECT_EQ(of("lpr").size(), 30u);
    for (const auto& e : of("lpr")) {
        ASSERT_EQ(e["plates"].size(), 1u);
        EXPECT_TRUE(e["plates"][0].contains("bbox"));
        EXPECT_FALSE(e["plates"][0].contains("text"));
    }
    ASSERT_EQ(of("plate_pass").size(), 1u);
    EXPECT_EQ(of("plate_pass")[0]["result"], "unreadable");
    EXPECT_FALSE(of("plate_pass")[0].contains("plate"));
    EXPECT_TRUE(of("plate_read").empty());
}

TEST_F(LprEngine, SmallPlateIsListedButNotRead) {
    make();
    drive(7, 30, 100, 15, 25);
    empty_frames(80);
    EXPECT_EQ(models.reads, 0);
    EXPECT_EQ(of("lpr").size(), 30u);
    EXPECT_EQ(of("plate_pass")[0]["result"], "unreadable");
    EXPECT_EQ(of("plate_pass")[0]["plate_px"], 25);
}

TEST_F(LprEngine, NoPlateFoundStillLogged) {
    make();
    for (int i = 0; i < 30; ++i) {
        tracked({{7, {100.f + 15 * i, 200, 300, 200}}, {8, {900, 200, 60, 150}, "person"}});
        frame();
    }
    empty_frames(80);
    EXPECT_TRUE(of("lpr").empty());
    ASSERT_EQ(of("plate_pass").size(), 1u);   // the person is not a vehicle
    EXPECT_EQ(of("plate_pass")[0]["result"], "unreadable");
    EXPECT_EQ(of("plate_pass")[0]["plate_px"], 0);
}

TEST_F(LprEngine, PlateGoesToOneOfTwoCars) {
    make();
    for (int i = 0; i < 30; ++i) {
        const float x = 100.f + 15 * i;
        models.plates = {{x + 250, 320, 50, 20}};   // seen in both crops, middle of car 8
        tracked({{7, {x, 200, 300, 200}}, {8, {x + 130, 210, 300, 200}}});
        frame();
    }
    for (const auto& e : of("lpr")) {
        ASSERT_EQ(e["plates"].size(), 1u);
        EXPECT_EQ(e["plates"][0]["track_id"], 8);
    }
    empty_frames(80);
    ASSERT_EQ(of("plate_pass").size(), 2u);
    for (const auto& e : of("plate_pass")) EXPECT_EQ(e["result"], e["track_id"] == 8 ? "confident" : "unreadable");
}

TEST_F(LprEngine, ScalesBoxesFromSubStream) {
    size(3840, 2160);
    make();
    models.plates = {{1500, 1300, 100, 40}};
    tracked({{7, {200, 150, 100, 80}}}, 640, 360);
    frame();
    EXPECT_NEAR(models.last_crop.w, 600 * 1.24, 2);
    EXPECT_NEAR(models.last_crop.x, 1200 - 72, 2);
    ASSERT_EQ(of("lpr").size(), 1u);
    EXPECT_EQ(of("lpr")[0]["plates"][0]["bbox"], json({1500, 1300, 100, 40}));
}

TEST_F(LprEngine, ParkedCarReportedOnce) {
    make();
    drive(7, 200, 400, 0);
    empty_frames(75);
    drive(8, 200, 400, 0);
    empty_frames(75);
    drive(9, 200, 400, 0);
    engine->stop();
    EXPECT_EQ(of("plate_pass").size(), 1u);
}

TEST_F(LprEngine, SplitTrackIsOneCar) {
    make();
    drive(7, 20);
    empty_frames(50);
    drive(12, 20, 500);
    empty_frames(80);
    EXPECT_EQ(of("plate_pass").size(), 1u);
    // Back within half a minute it is still the same event, later a new one.
    empty_frames(450);
    drive(13, 20);
    empty_frames(80);
    EXPECT_EQ(of("plate_pass").size(), 1u);
    empty_frames(760);
    drive(13, 20);
    empty_frames(80);
    EXPECT_EQ(of("plate_pass").size(), 2u);
}

TEST_F(LprEngine, StopsReadingWhenSure) {
    make();
    drive(7, 100, 100, 5);
    EXPECT_EQ(models.finds, 100);   // masks need the plate's place in every frame
    EXPECT_LE(models.reads, 12);
}

TEST_F(LprEngine, StopsReadingWhenItNeverHelps) {
    models.text = "";
    make();
    drive(7, 100, 100, 5);
    EXPECT_EQ(models.finds, 100);
    EXPECT_EQ(models.reads, 60);
}

TEST_F(LprEngine, KeepsReadingACarComingCloser) {
    models.text = "";
    make();
    drive(7, 80, 300, 0, 32);   // too far away to read, for longer than the limit
    models.text = "ABC123";
    for (int i = 0; i < 40; ++i) drive(7, 1, 300, 0, 35.f + 3 * i);
    engine->stop();
    EXPECT_EQ(of("plate_pass")[0]["result"], "confident");
}

TEST_F(LprEngine, WholeFrameFindsPlateWithoutVehicles) {
    EngineConfig cfg;
    cfg.whole_frame = true;
    make(cfg);
    size(1920, 1080);
    for (int i = 0; i < 20; ++i) {
        models.plates = {{200.f + 58 * i, 500, 60, 24}};   // crosses several tiles
        frame();
    }
    pts += 3500000;
    empty_frames(1);
    ASSERT_EQ(of("lpr").size(), 20u);
    for (const auto& e : of("lpr")) EXPECT_EQ(e["plates"].size(), 1u);
    ASSERT_EQ(of("plate_pass").size(), 1u);
    EXPECT_EQ(of("plate_pass")[0]["plate"], "ABC123");
    EXPECT_EQ(of("plate_pass")[0]["direction"], "right");
}

TEST_F(LprEngine, WholeFrameFindsPlateWiderThanTheOverlap) {
    EngineConfig cfg;
    cfg.whole_frame = true;
    make(cfg);
    size(1920, 1080);
    models.plates = {{700, 500, 400, 100}};   // fits in no single tile
    frame();
    EXPECT_EQ(of("lpr").size(), 1u);
}

TEST_F(LprEngine, LogFailureKeepsEventsFlowing) {
    const auto file = std::filesystem::temp_directory_path() / ("zm_lpr_engine_not_a_folder_" + std::to_string(std::random_device{}()));
    std::ofstream(file) << "x";
    PassLog log((file / "below").string(), 30);
    make({}, &log);
    for (int i = 0; i < 5; ++i) {
        models.text = "ABC12" + std::to_string(i);
        drive(20 + i, 20);
        empty_frames(80);
    }
    std::filesystem::remove(file);
    EXPECT_EQ(of("plate_pass").size(), 5u);
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_EQ(warnings[0].find("ABC12"), std::string::npos);
}

TEST_F(LprEngine, LogsThePassWithPictures) {
    const auto dir = std::filesystem::temp_directory_path() / ("zm_lpr_engine_log_" + std::to_string(std::random_device{}()));
    std::filesystem::remove_all(dir);
    PassLog log(dir.string(), 30);
    make({}, &log);
    drive(7, 20);
    engine->stop();
    ASSERT_EQ(of("plate_pass").size(), 1u);
    const json pass = of("plate_pass")[0];
    for (const char* key : {"plate_picture", "car_picture"})
        EXPECT_TRUE(std::filesystem::exists(dir / pass[key].get<std::string>())) << key;
    std::filesystem::remove_all(dir);
}

// The finder takes a patch of road for a plate, bigger than the real one. The
// reader knows better: nothing to read there.
TEST_F(LprEngine, WhatIsNotAPlateIsNotItsPicture) {
    const auto dir = std::filesystem::temp_directory_path() / ("zm_lpr_engine_road_" + std::to_string(std::random_device{}()));
    std::filesystem::remove_all(dir);
    PassLog log(dir.string(), 30);
    make({}, &log);
    models.text = "";
    drive(7, 2, 100, 15, 80);
    models.text = "ABC123";
    drive(7, 20, 130);
    engine->stop();
    ASSERT_EQ(of("plate_pass").size(), 1u);
    const json pass = of("plate_pass")[0];
    EXPECT_EQ(pass["plate"], "ABC123");
    EXPECT_EQ(pass["plate_px"], 50);
    EXPECT_LT(jpeg_width(dir / pass["plate_picture"].get<std::string>()), 80);
    std::filesystem::remove_all(dir);
}

TEST_F(LprEngine, WarnsAboutSmallAndOverexposedPlates) {
    make();
    std::fill(px.begin(), px.end(), 255);
    models.text = "";
    for (int i = 0; i < 40; ++i) {
        drive(20 + i, 10, 100, 40, 34);
        empty_frames(80);
    }
    EXPECT_EQ(of("plate_pass").size(), 40u);
    ASSERT_EQ(warnings.size(), 2u);   // one of each, not one per car
}

TEST_F(LprEngine, BrokenModelStillEndsVisits) {
    models.broken = true;
    make();
    drive(7, 20);
    empty_frames(80);
    EXPECT_EQ(of("plate_pass").size(), 1u);
    EXPECT_EQ(warnings.size(), 1u);
}

TEST_F(LprEngine, SaysWhetherItLookedAtAFrame) {
    make({}, nullptr);
    size(640, 480);
    tracked({{1, {100, 200, 300, 200}}});
    EXPECT_TRUE(engine->on_frame(0, pts, {px.data(), fw, fh, false}));
    models.broken = true;
    EXPECT_FALSE(engine->on_frame(0, pts, {px.data(), fw, fh, false}));
}

TEST_F(LprEngine, WarnsWhenBoxesHaveNoFrames) {
    make();
    for (int i = 0; i < 2000; ++i) {
        tracked({{i + 1, {100, 200, 300, 200}}});
        pts += kFrame;
    }
    EXPECT_EQ(warnings.size(), 1u);
    engine->stop();
    EXPECT_LT(of("plate_pass").size(), 800u);   // nothing piles up for ever
}

// decode_detect passes a frame on before it looks for vehicles, so the frame wins the race.
TEST_F(LprEngine, WaitsForBoxesThatComeAfterTheirFrame) {
    make({}, nullptr, 2000);
    drive(7, 1);   // boxes have been seen, so they are worth waiting for
    for (int i = 1; i <= 20; ++i) {
        const float x = 100.f + 15 * i;
        models.plates = {{x + 125, 320, 50, 20}};
        const uint64_t at = pts;
        std::thread detector([&, x, at] {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            engine->on_tracked({{"stream_id", 0}, {"pts_usec", at}, {"frame_w", fw}, {"frame_h", fh},
                                {"detections", {{{"label", "car"}, {"track_id", 7}, {"bbox", {x, 200, 300, 200}}}}}});
        });
        frame();
        detector.join();
    }
    EXPECT_EQ(of("lpr").size(), 21u);
    EXPECT_EQ(of("plate_read").size(), 1u);
}

// A detector may send nothing at all while the road is empty.
TEST_F(LprEngine, EmptyRoadIsNotWaitedForTwice) {
    make({}, nullptr, 200);
    drive(7, 1);
    const auto start = std::chrono::steady_clock::now();
    empty_frames(80);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(1000));
}

TEST_F(LprEngine, WarnsWhenBoxesAreAlwaysTooLate) {
    make();
    for (int i = 0; i < 400; ++i) {
        frame();
        pts -= kFrame;
        tracked({{7, {100.f + i, 200, 300, 200}}});
        pts += kFrame;
    }
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("late"), std::string::npos);
}

// The plate of a parked car may only come into view later.
TEST_F(LprEngine, ParkedCarIsReportedAgainOnceItsPlateIsRead) {
    make();
    const auto stand = [&](int track, int frames, bool plate) {
        while (frames--) {
            models.plates.clear();
            if (plate) models.plates = {{225, 320, 50, 20}};
            tracked({{track, {100, 200, 300, 200}}});
            frame();
        }
        empty_frames(80);
    };
    stand(7, 1000, false);
    ASSERT_EQ(of("plate_pass").size(), 1u);
    stand(8, 30, true);
    ASSERT_EQ(of("plate_pass").size(), 2u);
    EXPECT_EQ(of("plate_pass")[1]["plate"], "ABC123");
    empty_frames(800);   // well past the 30 s in which the same plate is one pass
    stand(9, 30, true);
    stand(10, 30, false);
    EXPECT_EQ(of("plate_pass").size(), 2u);
}

TEST_F(LprEngine, ParkedCarStaysReportedWhileOthersPass) {
    make();
    const auto parked = [&](int track, int frames) {
        models.text = "ABC123";
        while (frames--) {
            models.plates = {{225, 320, 50, 20}};
            tracked({{track, {100, 200, 300, 200}}});
            frame();
        }
        empty_frames(27);
    };
    parked(1, 800);
    for (int i = 0; i < 150; ++i) {
        models.text = "XYZ" + std::to_string(100 + i);
        drive(100 + i, 8, 500, 40);
        empty_frames(27);
        if (i % 20 == 19) parked(1000 + i, 12);
    }
    int passes = 0, reads = 0;
    for (const auto& e : events) {
        passes += e["type"] == "plate_pass" && e.value("plate", "") == "ABC123";
        reads += e["type"] == "plate_read" && e["plate"] == "ABC123";
    }
    EXPECT_EQ(passes, 1);
    EXPECT_EQ(reads, 1);   // alerts act on this one
}

TEST_F(LprEngine, ParkedCarDrivingOffIsRecorded) {
    make();
    drive(7, 200, 400, 0);
    empty_frames(80);
    ASSERT_EQ(of("plate_pass").size(), 1u);
    drive(8, 20, 400, 0);    // still there
    drive(8, 20, 400, 20);   // and off
    empty_frames(80);
    EXPECT_EQ(of("plate_pass").size(), 2u);
    EXPECT_EQ(of("plate_read").size(), 1u);
}

// A few reads are too few to be certain, but enough to know the car again.
TEST_F(LprEngine, DoubtfulPieceOfAKnownCarIsNotRecorded) {
    make();
    drive(7, 20);
    empty_frames(80);
    models.text = "ABC128";
    drive(8, 4, 400);
    empty_frames(80);
    ASSERT_EQ(of("plate_pass").size(), 1u);
    models.text = "XYZ789";   // but this is another car
    drive(9, 4, 400);
    empty_frames(80);
    drive(10, 4, 400);
    empty_frames(80);
    ASSERT_EQ(of("plate_pass").size(), 2u);
    EXPECT_EQ(of("plate_pass")[1]["result"], "doubtful");
}

TEST_F(LprEngine, CertainReadReplacesADoubtfulOne) {
    make();
    models.text = "ABC128";
    drive(7, 4);
    empty_frames(80);
    models.text = "ABC123";
    drive(8, 20, 400);
    empty_frames(80);
    const auto passes = of("plate_pass");
    ASSERT_EQ(passes.size(), 2u);
    EXPECT_FALSE(passes[0].contains("replaces_visit"));
    EXPECT_EQ(passes[1]["plate"], "ABC123");
    EXPECT_EQ(passes[1]["replaces_visit"], passes[0]["visit"]);
}

// Found again at once, under another number, before the first visit is over.
TEST_F(LprEngine, OnePlateReadForASplitTrack) {
    make();
    drive(7, 20);
    drive(8, 20, 400);
    empty_frames(80);
    EXPECT_EQ(of("plate_read").size(), 1u);
    EXPECT_EQ(of("plate_pass").size(), 1u);
}

// Small views may agree on a wrong plate until the car is close.
TEST_F(LprEngine, CloserViewsCorrectAnEarlyRead) {
    make();
    models.text = "ABC128";
    drive(7, 5, 100, 15, 35);
    ASSERT_EQ(of("plate_read").size(), 1u);
    models.text = "ABC123";
    drive(7, 12, 175, 15, 120);
    empty_frames(80);
    const auto reads = of("plate_read");
    ASSERT_EQ(reads.size(), 2u);
    EXPECT_EQ(reads[1]["plate"], "ABC123");
    EXPECT_EQ(reads[1]["replaces"], "ABC128");
    EXPECT_FALSE(reads[0].contains("replaces"));
    ASSERT_EQ(of("plate_pass").size(), 1u);
    EXPECT_EQ(of("plate_pass")[0]["plate"], "ABC123");
}

// A pole hides it for a second and a half; the plate shows on one side only.
TEST_F(LprEngine, CarBehindAPoleIsOneRecord) {
    for (const bool plate_first : {true, false}) {
        events.clear();
        make();
        const auto part = [&](int track, float x, bool plate) {
            for (int i = 0; i < 15; ++i, x += 15) {
                models.plates.clear();
                if (plate) models.plates = {{x + 125, 320, 50, 20}};
                tracked({{track, {x, 200, 300, 200}}});
                frame();
            }
        };
        part(7, 50, plate_first);
        empty_frames(37);
        part(8, 700, !plate_first);
        empty_frames(80);
        const auto passes = of("plate_pass");
        ASSERT_EQ(passes.size(), 1u);
        EXPECT_EQ(passes[0]["plate"], "ABC123");
        EXPECT_EQ(passes[0]["pts_usec"].get<uint64_t>() - passes[0]["first_pts_usec"].get<uint64_t>(), 66 * kFrame);
        EXPECT_EQ(of("plate_read").size(), 1u);
        pts += 60000000;
    }
}

// Two certain plates can't be one car, however well the halves fit.
TEST_F(LprEngine, OtherPlateBehindAPoleIsAnotherCar) {
    make();
    drive(7, 15, 50);
    empty_frames(37);
    models.text = "XYZ789";
    drive(8, 15, 700);
    empty_frames(80);
    const auto passes = of("plate_pass");
    ASSERT_EQ(passes.size(), 2u);
    EXPECT_NE(passes[0]["plate"], passes[1]["plate"]);
}

TEST_F(LprEngine, BoxSeenTwiceIsNotRecorded) {
    make();
    for (int i = 0; i < 2; ++i) {
        tracked({{7, {100.f + 100 * i, 200, 300, 200}}});
        frame();
    }
    empty_frames(80);
    EXPECT_TRUE(of("plate_pass").empty());
}

// A car far away shows for a moment between the leaves of a tree.
TEST_F(LprEngine, GlimpseOfACarIsNotRecorded) {
    make();
    for (int i = 0; i < 12; ++i) {
        tracked({{7, {100.f + i, 200, 60, 50}}});
        frame();
    }
    empty_frames(80);
    EXPECT_TRUE(of("plate_pass").empty());
    drive(8, 12, 600, 0);   // unless its plate can be read
    empty_frames(80);
    EXPECT_EQ(of("plate_pass").size(), 1u);
}

TEST_F(LprEngine, WithALineOnlyWhatCrossesItIsRecorded) {
    EngineConfig cfg;
    cfg.line = std::array<float, 4>{50, 0, 50, 100};   // x = 640
    make(cfg);
    const auto unread = [&](int track, float x, float step, int frames) {
        for (int i = 0; i < frames; ++i, x += step) {
            tracked({{track, {x, 200, 300, 200}}});
            frame();
        }
    };
    models.plates.clear();
    unread(7, 100, 15, 15);    // ends at 460 in the middle
    empty_frames(80);
    EXPECT_TRUE(of("plate_pass").empty());
    unread(8, 100, 15, 40);
    empty_frames(80);
    EXPECT_EQ(of("plate_pass").size(), 1u);
    unread(9, 900, -15, 40);   // either way
    empty_frames(80);
    EXPECT_EQ(of("plate_pass").size(), 2u);
    unread(10, 200, 15, 15);   // behind a pole while it crosses
    empty_frames(37);
    unread(11, 700, 15, 15);
    empty_frames(80);
    EXPECT_EQ(of("plate_pass").size(), 3u);
}

// Never lose a plate that was read for certain.
TEST_F(LprEngine, CertainPlateIsRecordedWithoutCrossingTheLine) {
    EngineConfig cfg;
    cfg.line = std::array<float, 4>{50, 0, 50, 100};
    make(cfg);
    drive(7, 15);
    empty_frames(80);
    ASSERT_EQ(of("plate_pass").size(), 1u);
    EXPECT_EQ(of("plate_pass")[0]["result"], "confident");
}

TEST_F(LprEngine, LineHasTwoEnds) {
    EngineConfig cfg;
    cfg.line = std::array<float, 4>{50, 60, 50, 100};   // the car passes above it
    make(cfg);
    models.plates.clear();
    for (int i = 0; i < 40; ++i) {
        tracked({{7, {100.f + 15 * i, 200, 300, 200}}});
        frame();
    }
    empty_frames(80);
    EXPECT_TRUE(of("plate_pass").empty());
}

TEST_F(LprEngine, StopClosesOpenVisits) {
    make();
    drive(7, 20);
    EXPECT_TRUE(of("plate_pass").empty());
    engine->stop();
    ASSERT_EQ(of("plate_pass").size(), 1u);
    EXPECT_EQ(of("plate_pass")[0]["plate"], "ABC123");
    engine->stop();
    EXPECT_EQ(of("plate_pass").size(), 1u);
}

TEST_F(LprEngine, EventsAndFramesOnTwoThreads) {   // for the thread sanitizer
    make();
    models.plates = {{225, 320, 50, 20}};
    std::atomic<uint64_t> sent{0};
    std::thread boxes([&] {
        for (int i = 1; i <= 500; ++i) {
            engine->on_tracked({{"stream_id", 0}, {"pts_usec", i * kFrame}, {"frame_w", fw}, {"frame_h", fh},
                                {"detections", {{{"label", "car"}, {"track_id", 1 + i / 100}, {"bbox", {100, 200, 300, 200}}}}}});
            sent = i;
        }
    });
    for (uint64_t i = 1; i <= 500; ++i) {
        while (sent < i) std::this_thread::yield();
        engine->on_frame(0, i * kFrame, {px.data(), fw, fh, false});
    }
    boxes.join();
    engine->stop();
    EXPECT_FALSE(of("lpr").empty());
    EXPECT_FALSE(of("plate_pass").empty());
}
