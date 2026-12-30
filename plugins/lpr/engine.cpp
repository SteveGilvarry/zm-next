#include "engine.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <limits>
#include <tuple>
#include <utility>

namespace zm::lpr {
namespace {

constexpr float kVehiclePad = .12f;
constexpr float kMinReadPx = 30;                    // narrower plates are never readable
constexpr int kSureViews = 10, kMaxReads = 60;
constexpr int kTile = 960, kTileOverlap = 160;
constexpr uint64_t kSecond = 1000000;
constexpr uint64_t kSameEvent = 30 * kSecond;       // the same plate again within this is the same event
constexpr size_t kMaxReported = 1000;
constexpr size_t kRecent = 20;
constexpr int kFewestBoxes = 3;
constexpr float kSmallPlatePx = 40;
constexpr int kMaxUnseen = 750;                     // box events without a frame, 30 s at 25 fps
constexpr int kMaxLate = 250;                       // box events in a row after their frame

bool is_vehicle(const std::string& label) {
    static const std::array<const char*, 4> kLabels = {"car", "truck", "bus", "motorcycle"};
    return std::find(kLabels.begin(), kLabels.end(), label) != kLabels.end();
}

float centre_x(const Box& b) { return b.x + b.w / 2; }
float centre_y(const Box& b) { return b.y + b.h / 2; }

Box padded(const Box& b, float pad) {
    const float p = pad * b.w;
    return {b.x - p, b.y - p, b.w + 2 * p, b.h + 2 * p};
}

bool holds_centre(const Box& outer, const Box& b) {
    const float x = centre_x(b), y = centre_y(b);
    return x >= outer.x && x <= outer.x + outer.w && y >= outer.y && y <= outer.y + outer.h;
}

bool same_plate(const Box& a, const Box& b) {   // one may be cut off by the edge of a crop
    const float w = std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x);
    const float h = std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y);
    return w > 0 && h > 0 && w * h > .5f * std::min(a.w * a.h, b.w * b.h);
}

const char* name(Verdict v) {
    return v == Verdict::Confident ? "confident" : v == Verdict::Doubtful ? "doubtful" : "unreadable";
}

double rounded(float v) { return std::round(v * 1000.) / 1000.; }

}  // namespace

Engine::Engine(EngineConfig cfg, PlateModels& models, PassLog* log, EngineOut out)
    : cfg_(std::move(cfg)), models_(models), log_(log), out_(std::move(out)) {}

Engine::Stream& Engine::stream(int id) {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    auto& s = streams_[id];
    if (!s) s = std::make_unique<Stream>(cfg_.whole_frame);
    return *s;
}

void Engine::on_tracked(const nlohmann::json& e) {
    if (cfg_.whole_frame) return;
    const int id = e.value("stream_id", 0);
    std::vector<Tracked> boxes;
    for (const auto& d : e.at("detections")) {
        const auto label = d.value("label", std::string());
        const auto box = d.value("bbox", std::vector<float>());
        if (is_vehicle(label) && box.size() == 4)
            boxes.push_back({d.value("track_id", 0), label, {box[0], box[1], box[2], box[3]}});
    }
    Stream& s = stream(id);
    s.box_w = e.value("frame_w", 0);
    s.box_h = e.value("frame_h", 0);
    const auto pts = e.value("pts_usec", uint64_t{0});
    const bool any = !boxes.empty();
    s.book.add_boxes(pts, std::move(boxes));
    Pending out;
    bool always_late = false;
    {
        std::lock_guard<std::mutex> lock(s.arrival_mutex);
        s.newest_box = pts;
        s.quiet = false;
        if (pts > s.newest_frame) s.late = 0;
        else if (any && ++s.late > kMaxLate) {
            always_late = true;
            s.late = 0;
        }
    }
    s.arrival.notify_all();
    if (always_late) {
        warn("late" + std::to_string(id),
             "stream " + std::to_string(id) + ": vehicle boxes come too late for their frames, so plates are missed", out);
        send(out);
        out = {};
    }
    if (++s.unseen > kMaxUnseen) {
        s.book.close_all();
        s.unseen = 0;
        warn("frames" + std::to_string(id),
             "stream " + std::to_string(id) + " has vehicle boxes but no frames reach lpr", out);
        send(out);
    }
}

// decode_detect passes a frame on before it detects, so the frame often gets here
// a few milliseconds ahead of its boxes. A detector may send nothing for an empty
// scene: after one wait in vain there are no more until boxes come again.
void Engine::wait_for_boxes(Stream& s, uint64_t pts) {
    std::unique_lock<std::mutex> lock(s.arrival_mutex);
    if (!s.quiet && !s.arrival.wait_for(lock, cfg_.box_wait, [&] { return s.newest_box >= pts; })) s.quiet = true;
    s.newest_frame = pts;
}

bool Engine::on_frame(int id, uint64_t pts, const FrameView& frame) {
    Stream& s = stream(id);
    s.unseen = 0;
    if (!cfg_.whole_frame) wait_for_boxes(s, pts);
    bool looked = true;
    Pending out;
    {
        std::lock_guard<std::mutex> lock(work_mutex_);
        join(s, id, out);
        try {
            look(s, id, pts, frame, out);
        } catch (const std::exception& e) {
            warn("model", std::string("can't look for plates: ") + e.what(), out);
            looked = false;
        }
        for (const auto& v : s.book.take_ended(pts)) finish(s, id, v, out);
    }
    send(out);
    return looked;
}

void Engine::stop() {
    Pending out;
    {
        std::lock_guard<std::mutex> work(work_mutex_);
        std::lock_guard<std::mutex> lock(streams_mutex_);
        for (auto& [id, s] : streams_) {
            const auto open = s->book.close_all();
            join(*s, id, out);
            for (const auto& v : open) finish(*s, id, v, out);
        }
    }
    send(out);
}

void Engine::look(Stream& s, int id, uint64_t pts, const FrameView& frame, Pending& out) {
    std::vector<Vehicle> vehicles;
    std::vector<Plate> plates;
    if (cfg_.whole_frame) {
        plates = find_in_frame(frame);
        vehicles = follow_plates(s, pts, plates);
    } else {
        vehicles = vehicles_at(s, pts, frame);
        plates = find_in_vehicles(vehicles, frame);
    }

    // A vehicle has one plate: the surest of those found on it.
    std::vector<const Plate*> own(vehicles.size(), nullptr);
    for (const auto& p : plates)
        if (p.vehicle >= 0 && (!own[p.vehicle] || p.score > own[p.vehicle]->score)) own[p.vehicle] = &p;

    for (size_t i = 0; i < vehicles.size(); ++i) {
        Vehicle& v = vehicles[i];
        Reading& r = s.readings[v.visit.id];
        if (own[i] && !read(r, *own[i], frame)) own[i] = nullptr;
        keep_pictures(r, v, own[i], frame);
        follow(r, v.box, frame);
        if (r.result.verdict == Verdict::Confident && r.announced != r.result.text) {
            const std::string before = std::exchange(r.announced, r.result.text);
            if (known(s.announced, r.result, v.visit)) continue;
            nlohmann::json e = {{"type", "plate_read"}, {"stream_id", id}, {"pts_usec", pts},
                                {"visit", v.visit.id}, {"track_id", v.visit.track_id}, {"label", v.visit.label},
                                {"result", name(r.result.verdict)}, {"plate", r.result.text},
                                {"confidence", rounded(r.result.confidence)}, {"views", r.result.views},
                                {"watchlisted", watchlisted(cfg_.watchlist, r.result.text)}};
            if (!before.empty()) e["replaces"] = before;   // closer views changed it
            out.events.push_back(std::move(e));
        }
    }

    if (plates.empty()) return;
    // Every plate, read or not: privacy_mask hides what this lists.
    nlohmann::json list = nlohmann::json::array();
    for (const auto& p : plates) {
        nlohmann::json one = {{"bbox", {std::lround(p.box.x), std::lround(p.box.y), std::lround(p.box.w), std::lround(p.box.h)}},
                              {"score", rounded(p.score)}};
        if (p.vehicle >= 0) {
            const Visit& v = vehicles[p.vehicle].visit;
            one["track_id"] = v.track_id;
            one["visit"] = v.id;
            const auto& result = s.readings[v.id].result;
            if (own[p.vehicle] == &p && result.verdict != Verdict::Unreadable) one["text"] = result.text;
        }
        list.push_back(std::move(one));
    }
    out.events.push_back({{"type", "lpr"}, {"stream_id", id}, {"pts_usec", pts},
                          {"frame_w", frame.w}, {"frame_h", frame.h}, {"plates", std::move(list)}});
}

std::vector<Engine::Vehicle> Engine::vehicles_at(Stream& s, uint64_t pts, const FrameView& frame) {
    std::vector<Vehicle> out;
    const int bw = s.box_w, bh = s.box_h;
    const float sx = bw > 0 ? static_cast<float>(frame.w) / bw : 1, sy = bh > 0 ? static_cast<float>(frame.h) / bh : 1;
    for (auto& [visit, b] : s.book.at(pts))
        out.push_back({std::move(visit), {b.x * sx, b.y * sy, b.w * sx, b.h * sy}, {}});
    return out;
}

std::vector<Engine::Plate> Engine::find_in_vehicles(std::vector<Vehicle>& vehicles, const FrameView& frame) {
    std::vector<Plate> plates;
    const auto add = [&](const Plate& p) {
        for (auto& have : plates) {
            if (!same_plate(have.box, p.box)) continue;
            if (p.box.w * p.box.h > have.box.w * have.box.h) have = p;
            return;
        }
        plates.push_back(p);
    };
    for (size_t i = 0; i < vehicles.size(); ++i) {
        RgbImage& crop = vehicles[i].crop;
        crop = crop_rgb(frame, vehicles[i].box, kVehiclePad);
        for (const auto& f : models_.find(crop, cfg_.min_score))
            add({{f.box.x + crop.x, f.box.y + crop.y, f.box.w, f.box.h}, f.score, static_cast<int>(i)});
    }
    // Where vehicles overlap, a plate belongs to the one it is nearest the middle of.
    for (auto& p : plates) {
        float nearest = std::numeric_limits<float>::infinity();
        for (size_t i = 0; i < vehicles.size(); ++i) {
            const Box& b = vehicles[i].box;
            const float d = std::abs(centre_x(b) - centre_x(p.box)) / b.w;
            if (holds_centre(padded(b, kVehiclePad), p.box) && d < nearest) {
                nearest = d;
                p.vehicle = static_cast<int>(i);
            }
        }
    }
    return plates;
}

std::vector<Engine::Plate> Engine::find_in_frame(const FrameView& frame) {
    std::vector<Plate> plates;
    const auto search = [&](const Box& area) {
        const RgbImage crop = crop_rgb(frame, area, 0);
        for (const auto& f : models_.find(crop, cfg_.min_score)) {
            const Plate p{{f.box.x + crop.x, f.box.y + crop.y, f.box.w, f.box.h}, f.score, -1};
            const auto have = std::find_if(plates.begin(), plates.end(), [&](const Plate& q) { return same_plate(q.box, p.box); });
            if (have == plates.end()) plates.push_back(p);
            else if (p.box.w * p.box.h > have->box.w * have->box.h) *have = p;
        }
    };
    const auto starts = [](int size) {
        std::vector<int> out{0};
        while (out.back() + kTile < size) out.push_back(std::min(out.back() + kTile - kTileOverlap, size - kTile));
        return out;
    };
    const auto xs = starts(frame.w), ys = starts(frame.h);
    for (const int y : ys)
        for (const int x : xs) search({static_cast<float>(x), static_cast<float>(y), kTile, kTile});
    // Plates wider than the overlap can be cut by every tile, but are big enough to see in the whole picture.
    if (xs.size() * ys.size() > 1) search({0, 0, static_cast<float>(frame.w), static_cast<float>(frame.h)});
    return plates;
}

// Each plate is its own vehicle here.
std::vector<Engine::Vehicle> Engine::follow_plates(Stream& s, uint64_t pts, std::vector<Plate>& plates) {
    auto& tracks = s.plate_tracks;
    tracks.erase(std::remove_if(tracks.begin(), tracks.end(),
                                [&](const PlateTrack& t) { return t.pts > pts || pts - t.pts > kSecond; }),
                 tracks.end());
    std::vector<Tracked> boxes;
    for (const auto& p : plates) {
        PlateTrack* best = nullptr;
        float nearest = std::numeric_limits<float>::infinity();
        for (auto& t : tracks) {
            if (t.pts == pts) continue;   // taken by another plate in this frame
            const float d = std::hypot(centre_x(t.box) - centre_x(p.box), centre_y(t.box) - centre_y(p.box));
            if ((iou(t.box, p.box) >= .2f || d <= std::max(t.box.w, p.box.w)) && d < nearest) {
                nearest = d;
                best = &t;
            }
        }
        if (!best) best = &tracks.emplace_back(PlateTrack{++s.last_plate_track, {}, 0});
        best->box = p.box;
        best->pts = pts;
        boxes.push_back({best->id, "plate", p.box});
    }
    s.book.add_boxes(pts, boxes);

    std::vector<Vehicle> out;
    for (auto& [visit, box] : s.book.at(pts)) {
        for (size_t i = 0; i < boxes.size(); ++i)
            if (boxes[i].track_id == visit.track_id) plates[i].vehicle = static_cast<int>(out.size());
        out.push_back({std::move(visit), box, {}});
    }
    return out;
}

// False: this isn't the plate, something else was taken for it.
bool Engine::read(Reading& r, const Plate& plate, const FrameView& frame) {
    const float px = plate.box.w;
    const float widest = std::exchange(r.plate_px, std::max(r.plate_px, px));
    const bool first = r.vote.views() == 0;
    if (px < kMinReadPx) return true;
    if (r.result.verdict == Verdict::Confident && r.vote.views() >= kSureViews) return true;
    // Past the limit only a clearly closer view is worth reading.
    if (r.reads >= kMaxReads && px < 1.05f * r.widest_read) return true;
    const auto probs = models_.read(crop_rgb(frame, plate.box, 0));
    ++r.reads;
    r.widest_read = std::max(r.widest_read, px);
    if (!r.vote.add(probs.p.data(), probs.slots, probs.classes, px)) {
        if (first) return true;   // maybe a plate too bright to read, so far
        r.plate_px = widest;
        return false;
    }
    if (first) {   // now what a plate looks like is known: forget what didn't read as one
        r.plate_px = px;
        r.best_plate = 0;
    }
    r.result = r.vote.result(cfg_.patterns);
    return true;
}

// Which way it went, for the line it has to cross to be recorded.
void Engine::follow(Reading& r, const Box& box, const FrameView& frame) const {
    if (!cfg_.line) return;
    const Point now{100 * centre_x(box) / frame.w, 100 * centre_y(box) / frame.h};
    r.crossed = r.crossed || crosses(r.at, now);
    if (!r.from) r.from = now;
    r.at = now;
}

bool Engine::crosses(const std::optional<Point>& a, const std::optional<Point>& b) const {
    const auto& l = cfg_.line;
    return l && a && b && zm::lpr::crosses(*a, *b, {(*l)[0], (*l)[1]}, {(*l)[2], (*l)[3]});
}

// The best view of the plate, or the biggest view of a vehicle with none found.
void Engine::keep_pictures(Reading& r, Vehicle& v, const Plate* plate, const FrameView& frame) {
    if (plate) {
        const float quality = plate->box.w * plate->score;
        if (quality <= r.best_plate) return;
        r.best_plate = quality;
        r.plate = crop_rgb(frame, plate->box, 0);
        r.overexposed = overexposed(r.plate);
    } else {
        const float area = v.box.w * v.box.h;
        if (r.best_plate > 0 || area <= r.best_car) return;
        r.best_car = area;
    }
    if (log_) r.car = cfg_.whole_frame ? crop_rgb(frame, v.box, 3) : std::move(v.crop);
}

// The earlier report of this vehicle, if there is one: a parked one, or one with
// the same plate less than half a minute ago. A doubtful plate may be off by one
// character. From here on this report is the latest.
std::optional<Engine::ReportedPlate> Engine::known(Reported& list, const PlateResult& result, const Visit& v) {
    const bool sure = result.verdict == Verdict::Confident;
    const bool parked = v.at_parked_spot && !v.moved;
    const auto off_by_one = [](const std::string& a, const std::string& b) {
        if (a.size() != b.size()) return false;
        int differ = 0;
        for (size_t i = 0; i < a.size(); ++i) differ += a[i] != b[i];
        return differ == 1;
    };
    for (auto it = list.rbegin(); it != list.rend(); ++it) {
        const bool near = v.first_pts <= it->last + kSameEvent && it->first <= v.last_pts + kSameEvent;
        if (it->plate == result.text ? !near && !parked : !near || (sure && it->sure) || !off_by_one(it->plate, result.text))
            continue;
        const ReportedPlate before = *it;
        ReportedPlate now = before;
        if (sure && !before.sure) now = {result.text, true, v.id, before.first, before.last};
        now.first = std::min(now.first, v.first_pts);
        now.last = std::max(now.last, v.last_pts);
        list.erase(std::next(it).base());
        list.push_back(std::move(now));
        return before;
    }
    list.push_back({result.text, sure, v.id, v.first_pts, v.last_pts});
    if (list.size() > kMaxReported) list.pop_front();
    return std::nullopt;
}

// Two visits turned out to be one vehicle that was hidden in between: keep the
// better reading. Two certain plates that differ are two vehicles after all.
void Engine::join(Stream& s, int id, Pending& out) {
    for (const auto& [part, whole] : s.book.take_joined()) {
        const auto rest = s.readings.find(part.id);
        if (rest == s.readings.end()) continue;
        Reading& have = s.readings[whole];
        Reading& more = rest->second;
        const bool both = have.result.verdict == Verdict::Confident && more.result.verdict == Verdict::Confident;
        if (both && have.result.text != more.result.text) {
            finish(s, id, part, out);
            continue;
        }
        const bool crossed = have.crossed || more.crossed || crosses(have.at, more.from);   // or while hidden
        const auto from = have.from ? have.from : more.from, at = more.at ? more.at : have.at;
        const auto worth = [](const Reading& r) { return std::make_tuple(r.result.verdict, r.vote.views(), r.best_plate, r.best_car); };
        if (worth(more) > worth(have)) std::swap(have, more);
        if (have.announced.empty()) have.announced = more.announced;
        have.crossed = crossed;
        have.from = from;
        have.at = at;
        s.readings.erase(rest);
    }
}

void Engine::finish(Stream& s, int id, const Visit& v, Pending& out) {
    Reading r;
    if (const auto it = s.readings.find(v.id); it != s.readings.end()) {
        r = std::move(it->second);
        s.readings.erase(it);
    }
    const bool sure = r.result.verdict == Verdict::Confident;
    // A slip of the detector, or a glimpse of a car far away, is not a car passing.
    const bool glimpse = v.boxes < kFewestBoxes || (!v.moved && v.last_pts < v.first_pts + kSecond);
    if (glimpse && r.result.verdict == Verdict::Unreadable) return;
    if (v.at_parked_spot && !v.moved && !sure) return;   // reported when it first parked
    if (cfg_.line && !r.crossed && !sure) return;
    const bool drove_off = v.at_parked_spot && v.moved;
    std::optional<ReportedPlate> before;
    if (!r.result.text.empty()) before = known(s.reported, r.result, v);
    if (before && !drove_off && (before->sure || !sure)) return;

    nlohmann::json pass = {{"type", "plate_pass"}, {"stream_id", id}, {"pts_usec", v.last_pts}, {"first_pts_usec", v.first_pts},
                           {"visit", v.id}, {"track_id", v.track_id}, {"label", v.label}, {"direction", direction(v)},
                           {"result", name(r.result.verdict)}, {"confidence", rounded(r.result.confidence)},
                           {"views", r.result.views}, {"plate_px", std::lround(r.plate_px)},
                           {"watchlisted", watchlisted(cfg_.watchlist, r.result.text)}};
    if (r.result.verdict != Verdict::Unreadable) pass["plate"] = r.result.text;
    if (before && sure && !before->sure) pass["replaces_visit"] = before->visit;   // that one was doubtful
    if (log_) {
        std::string error;
        if (!log_->write(pass, r.plate, r.car, error)) warn("log", "can't keep the log: " + error, out);
    }
    out.events.push_back(std::move(pass));

    s.recent.emplace_back(r.plate_px > 0 && r.plate_px < kSmallPlatePx, r.overexposed);
    if (s.recent.size() > kRecent) s.recent.pop_front();
    if (s.recent.size() < kRecent) return;
    const auto most = [&](auto pick) {
        return 2 * static_cast<size_t>(std::count_if(s.recent.begin(), s.recent.end(), pick)) > kRecent;
    };
    const std::string where = "stream " + std::to_string(id) + ": most ";
    if (most([](const auto& p) { return p.first; }))
        warn("small" + std::to_string(id), where + "plates are under 40 pixels wide, too small to read; zoom in or move the camera closer", out);
    if (most([](const auto& p) { return p.second; }))
        warn("bright" + std::to_string(id), where + "plates are overexposed; use a faster shutter or less gain", out);
}

void Engine::warn(const std::string& kind, const std::string& text, Pending& out) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(warn_mutex_);
    const auto [it, first] = warned_.emplace(kind, now);
    if (!first && now - it->second < std::chrono::hours(1)) return;
    it->second = now;
    out.warnings.push_back(text);
}

void Engine::send(const Pending& p) const {
    if (out_.warn)
        for (const auto& w : p.warnings) out_.warn(w);
    if (out_.publish)
        for (const auto& e : p.events) out_.publish(e);
}

}  // namespace zm::lpr
