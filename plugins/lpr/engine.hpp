#pragma once

// Joins the parts: tracked boxes and frames in, plate events out.

#include "pass_log.hpp"
#include "plate_models.hpp"
#include "plate_vote.hpp"
#include "visit_book.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace zm::lpr {

struct EngineConfig {
    bool whole_frame = false;             // search the whole picture, not each vehicle
    std::vector<std::string> patterns;    // from expand_formats; empty allows any
    std::vector<std::string> watchlist;
    float min_score = .4f;                // of the plate finder
    std::optional<std::array<float, 4>> line{};   // x1 y1 x2 y2, percent of the picture: record what crosses it
    std::chrono::milliseconds box_wait{200};   // longest to wait for a frame's boxes
};

struct EngineOut {
    std::function<void(const nlohmann::json&)> publish;
    std::function<void(const std::string&)> warn;   // never contains plate text
};

class Engine {
public:
    // `log` may be null. Neither callback is called with a lock held.
    Engine(EngineConfig cfg, PlateModels& models, PassLog* log, EngineOut out);

    void on_tracked(const nlohmann::json& tracked_detection);        // event thread
    // Frame thread. False when the models could not look at the frame.
    bool on_frame(int stream, uint64_t pts, const FrameView& frame);
    void stop();                                                      // closes open visits

private:
    // What has been read of one vehicle so far.
    struct Reading {
        PlateVote vote;
        PlateResult result;
        std::string announced;   // the plate last sent as plate_read
        int reads = 0;
        float widest_read = 0, plate_px = 0;
        float best_plate = 0, best_car = 0;   // how good the pictures kept so far are
        RgbImage plate, car;
        bool overexposed = false;
        // Where its middle was, in percent of the picture; only kept with a line.
        std::optional<Point> from, at;
        bool crossed = false;
    };
    struct PlateTrack { int id; Box box; uint64_t pts; };
    struct ReportedPlate { std::string plate; bool sure; uint64_t visit, first, last; };
    using Reported = std::deque<ReportedPlate>;   // least recently seen first
    struct Stream {
        explicit Stream(bool whole_frame) : book(whole_frame) {}   // plates are followed here
        VisitBook book;
        std::atomic<int> box_w{0}, box_h{0};    // the picture size the boxes are in
        std::atomic<int> unseen{0};             // box events since the last frame
        std::mutex arrival_mutex;               // the next five; never held with another lock
        std::condition_variable arrival;
        uint64_t newest_box = 0, newest_frame = 0;
        bool quiet = true;                      // no boxes are coming, so don't wait for them
        int late = 0;                           // box events in a row that missed their frame
        // Below: under work_mutex_.
        std::map<uint64_t, Reading> readings;   // by visit
        std::vector<PlateTrack> plate_tracks;   // whole_frame only
        int last_plate_track = 0;
        Reported announced, reported;           // sent as plate_read, as plate_pass
        std::deque<std::pair<bool, bool>> recent;   // small, overexposed
    };
    struct Plate { Box box; float score = 0; int vehicle = -1; };
    struct Vehicle { Visit visit; Box box; RgbImage crop; };
    struct Pending {   // sent once no lock is held
        std::vector<nlohmann::json> events;
        std::vector<std::string> warnings;
    };

    Stream& stream(int id);
    void wait_for_boxes(Stream& s, uint64_t pts);
    std::vector<Vehicle> vehicles_at(Stream& s, uint64_t pts, const FrameView& frame);
    std::vector<Plate> find_in_vehicles(std::vector<Vehicle>& vehicles, const FrameView& frame);
    std::vector<Plate> find_in_frame(const FrameView& frame);
    std::vector<Vehicle> follow_plates(Stream& s, uint64_t pts, std::vector<Plate>& plates);
    void look(Stream& s, int id, uint64_t pts, const FrameView& frame, Pending& out);
    bool read(Reading& r, const Plate& plate, const FrameView& frame);
    void follow(Reading& r, const Box& box, const FrameView& frame) const;
    bool crosses(const std::optional<Point>& a, const std::optional<Point>& b) const;
    void keep_pictures(Reading& r, Vehicle& v, const Plate* plate, const FrameView& frame);
    static std::optional<ReportedPlate> known(Reported& list, const PlateResult& result, const Visit& v);
    void join(Stream& s, int id, Pending& out);
    void finish(Stream& s, int id, const Visit& v, Pending& out);
    void warn(const std::string& kind, const std::string& text, Pending& out);
    void send(const Pending& p) const;

    const EngineConfig cfg_;
    PlateModels& models_;
    PassLog* const log_;
    const EngineOut out_;

    std::mutex streams_mutex_;
    std::map<int, std::unique_ptr<Stream>> streams_;
    std::mutex work_mutex_;
    std::mutex warn_mutex_;
    std::map<std::string, std::chrono::steady_clock::time_point> warned_;
};

}  // namespace zm::lpr
