#include "pass_log.hpp"

#include "../common/image_encode.hpp"

#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>

namespace fs = std::filesystem;

namespace zm::lpr {
namespace {

std::tm local(std::time_t t) {
    std::tm out{};
#ifdef _WIN32
    localtime_s(&out, &t);
#else
    localtime_r(&t, &out);
#endif
    return out;
}

std::string format(const std::tm& t, const char* how) {
    char buf[64];
    return {buf, std::strftime(buf, sizeof buf, how, &t)};
}

// "2026-12-25" and a real date.
bool is_day(const std::string& s) {
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') return false;
    for (const size_t i : {0, 1, 2, 3, 5, 6, 8, 9})
        if (s[i] < '0' || s[i] > '9') return false;
    std::tm t{};
    t.tm_year = std::stoi(s.substr(0, 4)) - 1900;
    t.tm_mon = std::stoi(s.substr(5, 2)) - 1;
    t.tm_mday = std::stoi(s.substr(8, 2));
    t.tm_hour = 12;
    t.tm_isdst = -1;
    return std::mktime(&t) != -1 && format(t, "%Y-%m-%d") == s;
}

bool ends_with(const std::string& s, const std::string& end) {
    return s.size() >= end.size() && s.compare(s.size() - end.size(), end.size(), end) == 0;
}

void only_owner(const fs::path& p, fs::perms perms) {
#ifndef _WIN32
    fs::permissions(p, perms);
#else
    (void)p;
    (void)perms;
#endif
}

void make_folder(const fs::path& p) {
    if (fs::is_directory(p)) return;
    fs::create_directories(p);
    only_owner(p, fs::perms::owner_all);
}

// Opens for appending. A new file is made private before anything goes in it.
std::ofstream open(const fs::path& p) {
    const bool is_new = !fs::exists(p);
    std::ofstream out(p, std::ios::binary | std::ios::app);
    if (!out) throw std::runtime_error("can't write " + p.string());
    if (is_new) only_owner(p, fs::perms::owner_read | fs::perms::owner_write);
    return out;
}

void save_jpeg(const fs::path& p, const RgbImage& img) {
    std::vector<uint8_t> jpeg;
    if (!zm::img::encode_rgb24_to_jpeg(img.px.data(), img.w, img.h, jpeg))
        throw std::runtime_error("can't encode " + p.string());
    auto out = open(p);
    out.write(reinterpret_cast<const char*>(jpeg.data()), static_cast<std::streamsize>(jpeg.size()));
    out.close();
    if (!out) {
        std::error_code ec;
        fs::remove(p, ec);
        throw std::runtime_error("can't write " + p.string());
    }
}

}  // namespace

PassLog::PassLog(std::string dir, int keep_days, std::function<std::time_t()> now)
    : dir_(std::move(dir)), keep_days_(keep_days), now_(std::move(now)) {
    if (!now_) now_ = [] { return std::time(nullptr); };
}

bool PassLog::write(nlohmann::json& pass, const RgbImage& plate, const RgbImage& car, std::string& error) {
    error.clear();
    const auto attempt = [&](auto&& what) {
        try {
            what();
        } catch (const std::exception& e) {
            if (error.empty()) error = e.what();
        }
    };
    const std::tm t = local(now_());
    const std::string day = format(t, "%Y-%m-%d");
    if (day != pruned_on_) {
        pruned_on_ = day;
        attempt([&] {
            std::string e;
            prune(e);
            if (!e.empty()) throw std::runtime_error(e);
        });
    }
    attempt([&] {
        make_folder(dir_);
        pass["time"] = format(t, "%Y-%m-%dT%H:%M:%S%z");

        const fs::path folder = fs::path(dir_) / day;
        const std::string stem = format(t, "%H%M%S") + "-" + std::to_string(pass.value("stream_id", 0)) + "-" +
                                 std::to_string(pass.value("visit", uint64_t{0}));
        const auto taken = [&](const std::string& s) {
            return fs::exists(folder / (s + "-plate.jpg")) || fs::exists(folder / (s + "-car.jpg"));
        };
        std::string name = stem;
        for (int n = 2; taken(name); ++n) name = stem + "-" + std::to_string(n);

        const auto picture = [&](const char* key, const char* end, const RgbImage& img) {
            if (img.w <= 0) return;
            attempt([&] {
                make_folder(folder);
                save_jpeg(folder / (name + end), img);
                pass[key] = day + "/" + name + end;
            });
        };
        picture("plate_picture", "-plate.jpg", plate);
        picture("car_picture", "-car.jpg", car);

        const fs::path file = fs::path(dir_) / (day + ".jsonl");
        const std::string line = pass.dump() + "\n";
        auto out = open(file);
        out.write(line.data(), static_cast<std::streamsize>(line.size()));
        out.close();
        if (!out) throw std::runtime_error("can't write " + file.string());
    });
    return error.empty();
}

int PassLog::prune(std::string& error) {
    if (keep_days_ <= 0) return 0;
    std::tm t = local(now_());
    t.tm_mday -= keep_days_;
    t.tm_hour = 12;
    t.tm_isdst = -1;
    std::mktime(&t);
    const std::string oldest = format(t, "%Y-%m-%d");

    std::set<std::string> days;
    try {
        if (!fs::is_directory(dir_)) return 0;
        std::vector<fs::path> entries;   // listed first: deleting while listing is unspecified
        for (const auto& e : fs::directory_iterator(dir_)) entries.push_back(e.path());
        for (const auto& path : entries) {
            const std::string name = path.filename().string();
            const bool lines = ends_with(name, ".jsonl");
            const std::string day = lines ? name.substr(0, name.size() - 6) : name;
            if (!is_day(day) || day >= oldest) continue;
            const auto type = fs::symlink_status(path).type();
            if (type == fs::file_type::symlink || (lines && type == fs::file_type::regular)) {
                if (fs::remove(path)) days.insert(day);
            } else if (!lines && type == fs::file_type::directory) {
                std::vector<fs::path> pictures;
                for (const auto& e : fs::directory_iterator(path)) {
                    const std::string file = e.path().filename().string();
                    if (!e.is_directory() && (ends_with(file, "-plate.jpg") || ends_with(file, "-car.jpg")))
                        pictures.push_back(e.path());
                }
                for (const auto& p : pictures) fs::remove(p);
                if (fs::is_empty(path)) fs::remove(path);
                if (!pictures.empty()) days.insert(day);
            }
        }
    } catch (const std::exception& e) {
        error = e.what();
    }
    return static_cast<int>(days.size());
}

}  // namespace zm::lpr
