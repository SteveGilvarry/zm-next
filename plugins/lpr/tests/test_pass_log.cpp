// The daily log: lines, pictures and deleting old days.
#include "../pass_log.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <random>

namespace fs = std::filesystem;
using namespace zm::lpr;
using nlohmann::json;

namespace {
constexpr std::time_t kDay = 24 * 3600;

std::time_t local(int y, int m, int d, int hh = 12, int mm = 0, int ss = 0) {
    std::tm t{};
    t.tm_year = y - 1900;
    t.tm_mon = m - 1;
    t.tm_mday = d;
    t.tm_hour = hh;
    t.tm_min = mm;
    t.tm_sec = ss;
    t.tm_isdst = -1;
    return std::mktime(&t);
}

RgbImage picture(int w, int h) {
    RgbImage img;
    img.w = w;
    img.h = h;
    img.px.assign(static_cast<size_t>(w) * h * 3, 90);
    return img;
}

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void put(const fs::path& p) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << "x";
}

class PassLogTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir = fs::temp_directory_path() / ("zm_lpr_log_" + std::to_string(std::random_device{}()));
        fs::create_directories(dir);
    }
    void TearDown() override { fs::remove_all(dir); }

    json pass() const { return {{"type", "plate_pass"}, {"stream_id", 2}, {"visit", 7}, {"plate", "ABC123"}}; }

    fs::path dir;
    std::time_t clock = local(2026, 12, 25, 14, 3, 21);
    std::function<std::time_t()> now = [this] { return clock; };
    std::string error;
};
}  // namespace

TEST_F(PassLogTest, WritesLineAndPictures) {
    PassLog log((dir / "plates").string(), 30, now);   // makes the folder itself
    json p = pass();
    ASSERT_TRUE(log.write(p, picture(60, 20), picture(301, 200), error)) << error;
    json q = pass();
    q["visit"] = 8;
    ASSERT_TRUE(log.write(q, picture(60, 20), picture(301, 200), error)) << error;

    std::ifstream in(dir / "plates" / "2026-12-25.jsonl");
    std::string line;
    std::vector<json> lines;
    while (std::getline(in, line)) lines.push_back(json::parse(line));
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[0], p);
    EXPECT_EQ(p["plate"], "ABC123");
    EXPECT_EQ(p["time"].get<std::string>().substr(0, 19), "2026-12-25T14:03:21");
    EXPECT_EQ(p["plate_picture"], "2026-12-25/140321-2-7-plate.jpg");
    EXPECT_EQ(p["car_picture"], "2026-12-25/140321-2-7-car.jpg");
    for (const char* key : {"plate_picture", "car_picture"})
        EXPECT_EQ(slurp(dir / "plates" / p[key].get<std::string>()).substr(0, 2), "\xFF\xD8") << key;
#ifndef _WIN32
    const auto mode = [&](const fs::path& f) { return fs::status(f).permissions(); };
    EXPECT_EQ(mode(dir / "plates"), fs::perms::owner_all);
    EXPECT_EQ(mode(dir / "plates" / "2026-12-25"), fs::perms::owner_all);
    const auto file = fs::perms::owner_read | fs::perms::owner_write;
    EXPECT_EQ(mode(dir / "plates" / "2026-12-25.jsonl"), file);
    EXPECT_EQ(mode(dir / "plates" / "2026-12-25" / "140321-2-7-car.jpg"), file);
#endif
}

TEST_F(PassLogTest, NeverOverwritesAPicture) {   // two cameras sharing a folder
    json a = pass(), b = pass();
    ASSERT_TRUE(PassLog(dir.string(), 30, now).write(a, picture(60, 20), picture(300, 200), error)) << error;
    ASSERT_TRUE(PassLog(dir.string(), 30, now).write(b, picture(60, 20), picture(300, 200), error)) << error;
    EXPECT_NE(a["car_picture"], b["car_picture"]);
    EXPECT_NE(a["plate_picture"], b["plate_picture"]);
}

TEST_F(PassLogTest, NoPlatePictureWhenEmpty) {
    PassLog log(dir.string(), 30, now);
    json p = pass();
    ASSERT_TRUE(log.write(p, {}, picture(300, 200), error)) << error;
    EXPECT_FALSE(p.contains("plate_picture"));
    EXPECT_TRUE(p.contains("car_picture"));
}

TEST_F(PassLogTest, DeletesOnlyOldDays) {
    for (const char* day : {"2026-11-24", "2026-11-25"}) {   // 31 and 30 days ago
        put(dir / day / "120000-0-1-car.jpg");
        put(dir / day / "120000-0-1-plate.jpg");
        put(dir / (std::string(day) + ".jsonl"));
    }
    PassLog log(dir.string(), 30, now);
    EXPECT_EQ(log.prune(error), 1) << error;
    EXPECT_FALSE(fs::exists(dir / "2026-11-24"));
    EXPECT_FALSE(fs::exists(dir / "2026-11-24.jsonl"));
    EXPECT_TRUE(fs::exists(dir / "2026-11-25" / "120000-0-1-car.jpg"));
    EXPECT_TRUE(fs::exists(dir / "2026-11-25.jsonl"));
}

TEST_F(PassLogTest, WritingPrunesOncePerDay) {
    PassLog log(dir.string(), 30, now);
    json p = pass();
    put(dir / "2026-11-24.jsonl");
    ASSERT_TRUE(log.write(p, {}, {}, error)) << error;
    EXPECT_FALSE(fs::exists(dir / "2026-11-24.jsonl"));
    clock += kDay;
    put(dir / "2026-11-25.jsonl");
    ASSERT_TRUE(log.write(p, {}, {}, error)) << error;
    EXPECT_FALSE(fs::exists(dir / "2026-11-25.jsonl"));
}

TEST_F(PassLogTest, ZeroDaysKeepsEverything) {
    put(dir / "2020-01-01.jsonl");
    EXPECT_EQ(PassLog(dir.string(), 0, now).prune(error), 0);
    EXPECT_TRUE(fs::exists(dir / "2020-01-01.jsonl"));
}

TEST_F(PassLogTest, NeverDeletesOtherFiles) {
    const std::vector<fs::path> others = {
        dir / "notes.txt", dir / "2020-01-01-holiday" / "beach.jpg", dir / "2020-13-45.jsonl", dir / "2020-02-30.jsonl",
        // A recorder's folders can have dates for names too.
        dir / "2020-01-02" / "1234" / "video.mp4", dir / "2020-01-02" / "photo.jpg"};
    for (const auto& p : others) put(p);
    put(dir / "2020-01-02" / "120000-0-1-car.jpg");
    PassLog(dir.string(), 30, now).prune(error);
    for (const auto& p : others) EXPECT_TRUE(fs::exists(p)) << p;
    EXPECT_FALSE(fs::exists(dir / "2020-01-02" / "120000-0-1-car.jpg"));
}

TEST_F(PassLogTest, DoesNotFollowLinks) {
    const auto target = dir / "elsewhere";
    put(target / "120000-0-1-car.jpg");
    std::error_code ec;
    fs::create_directory_symlink(target, dir / "2020-01-01", ec);
    if (ec) GTEST_SKIP() << "no symlinks here";
    PassLog(dir.string(), 30, now).prune(error);
    EXPECT_FALSE(fs::exists(fs::symlink_status(dir / "2020-01-01")));
    EXPECT_TRUE(fs::exists(target / "120000-0-1-car.jpg"));
}

TEST_F(PassLogTest, UnwritableFolderReportsError) {
    put(dir / "file");
    PassLog log((dir / "file" / "below").string(), 30, now);
    json p = pass();
    EXPECT_FALSE(log.write(p, picture(60, 20), picture(300, 200), error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(p.contains("car_picture"));
}
