// zm-redact - makes a copy of a recording with people, faces, plates or vehicles
// covered. zm-api runs it for a redacted export; docs/Redacted_Export.md has the
// job file and the output.
//
// It uses the same plugins as a camera's pipeline, in an offline PluginManager
// that drops nothing, and goes over the file twice:
//
//   scan:  capture_file -> decode_ffmpeg -> detect_onnx -> tracker, recognize_face, lpr
//   mask:  capture_file -> decode_ffmpeg -> privacy_mask -> encode_ffmpeg -> store
//
// Between the two, redact_plan.hpp works out what to cover on each frame. Last,
// the finished copy is read back and compared with that plan.
//
// Nothing that looks redacted may leave here unless it is. Every doubt is an
// error, and an error leaves no copy behind.

#include "redact/recording.hpp"
#include "redact/redact_plan.hpp"

#include "image_encode.hpp"   // plugins/common
#include "draw.hpp"           // plugins/overlay
#include "mask_util.hpp"      // plugins/privacy_mask

#include "zm/EventBus.hpp"
#include "zm/PipelineLoader.hpp"
#include "zm/PluginManager.hpp"
#include "zm/sha256.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

using nlohmann::json;
namespace fs = std::filesystem;
using namespace zm::redact;

namespace {

constexpr double kMostUnchecked = 0.1;   // of the frames, before the job fails

[[noreturn]] void fail(const std::string& why) { throw std::runtime_error(why); }

// Progress and the result go to the real stdout, one JSON object a line. The
// plugins' log, which also uses stdout, goes to stderr.
class Report {
public:
    Report() {
        std::fflush(stdout);
        out_ = fdopen(dup(1), "w");
        dup2(2, 1);
    }
    void line(const json& j) {
        std::lock_guard<std::mutex> lock(mutex_);
        std::fprintf(out_, "%s\n", j.dump(-1, ' ', false, json::error_handler_t::replace).c_str());
        std::fflush(out_);
    }
    // `part` of the stage that runs from `from` to `to` of the whole job.
    void progress(const char* stage, double from, double to, double part) {
        const double all = from + (to - from) * std::clamp(part, 0.0, 1.0);
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stage == last_stage_ && now - last_ < std::chrono::milliseconds(500)) return;
            last_stage_ = stage;
            last_ = now;
        }
        line({{"event", "progress"}, {"stage", stage}, {"progress", std::round(all * 1000) / 1000}});
    }

private:
    std::mutex mutex_;
    FILE* out_ = nullptr;
    std::string last_stage_;
    std::chrono::steady_clock::time_point last_{};
};

struct Job {
    std::string task;                 // preview | export
    std::string input, output_dir, scan_file;
    Choice choice;
    std::string style = "solid";      // solid | pixelate
    bool sound = false;
    json regions = json::array();     // percent of the picture
    json objects, face, plate;        // detector settings; null when not set up
    int threads = 4;
    size_t preview_frames = 12;
};

Job read_job(std::istream& in) {
    const json j = json::parse(in);
    Job job;
    job.task = j.at("task").get<std::string>();
    if (job.task != "preview" && job.task != "export") fail("task must be preview or export");
    job.input = j.at("input").get<std::string>();
    job.output_dir = j.at("output_dir").get<std::string>();
    job.scan_file = j.value("scan_file", std::string());
    for (const auto& c : j.value("cover", std::vector<std::string>())) {
        if (c == "people") job.choice.people = true;
        else if (c == "faces") job.choice.faces = true;
        else if (c == "plates") job.choice.plates = true;
        else if (c == "vehicles") job.choice.vehicles = true;
        else fail("cover knows people, faces, plates and vehicles, not " + c);
    }
    const auto keep = j.value("keep", std::vector<int>());
    job.choice.keep = {keep.begin(), keep.end()};
    job.choice.occupants = j.value("occupants", true);
    job.style = j.value("style", job.style);
    if (job.style != "solid" && job.style != "pixelate") fail("style must be solid or pixelate");
    job.sound = j.value("sound", false);
    job.regions = j.value("regions", json::array());
    job.objects = j.value("objects", json());
    job.face = j.value("face", json());
    job.plate = j.value("plate", json());
    job.threads = std::clamp(j.value("threads", 4), 1, 64);
    job.preview_frames = std::clamp<size_t>(j.value("preview_frames", 12u), 1, 50);
    if (job.task == "export" && !job.choice.people && !job.choice.faces && !job.choice.plates && !job.choice.vehicles)
        fail("nothing to cover: name people, faces, plates or vehicles");
    if (!job.objects.is_object() || job.objects.value("model_path", std::string()).empty())
        fail("no object detection model is set");
    // A filter could leave out what must be covered. zm-infer doesn't say what kind of
    // model it runs, which decides the scores that count, so this loads its own.
    job.objects.erase("class_filter");
    job.objects.erase("infer_endpoint");
    if (const auto names = job.objects.value("class_names", std::vector<std::string>()); !names.empty()) {
        const auto knows = [&](const std::string& name) { return std::find(names.begin(), names.end(), name) != names.end(); };
        if ((job.choice.people || job.choice.faces) && !knows("person")) fail("the object detection model doesn't find people");
        if ((job.choice.vehicles || job.choice.plates) && !knows("car")) fail("the object detection model doesn't find vehicles");
    }
    return job;
}

// ---- running a pipeline over the file ----------------------------------------

json node(const char* kind, json cfg, json children = json::array(), int queue = 2) {
    return {{"id", kind}, {"kind", kind}, {"cfg", std::move(cfg)}, {"queue_depth", queue}, {"children", std::move(children)}};
}

struct Watch {
    std::function<void(const std::string& kind, const zm_frame_hdr_t&)> seen, checked;
    std::function<void(const json&)> event;
};

// Runs `tree` over the whole of its input, then returns. Throws when the input
// could not be read to its end or a plugin did not start.
void run_pipeline(const json& tree, const Watch& watch) {
    zm::PipelineLoader loader("");
    if (!loader.loadText(json{{"name", "redact"}, {"root", true}, {"plugins", json::array({tree})}}.dump()))
        fail("the pipeline can't be built");
    std::vector<std::string> kinds;
    for (const auto& p : loader.getPipeline()) kinds.push_back(fs::path(p.path).stem().string());

    std::mutex mutex;
    std::condition_variable ended;
    bool done = false;
    std::string trouble;
    int width = 0, height = 0;
    auto& bus = zm::EventBus::instance();
    const auto sub = bus.subscribe("plugin_event", [&](const std::string& text) {
        const json e = json::parse(text, nullptr, false);
        if (!e.is_object()) return;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (e.value("type", std::string()) == "input_ended") {
                done = true;
                if (const auto why = e.value("error", std::string()); !why.empty())
                    trouble = "the recording can't be read to its end: " + why;
                ended.notify_all();
            } else if (e.value("event", std::string()) == "DecodedFormat") {
                const int w = e.value("width", 0), h = e.value("height", 0);
                if (width && (w != width || h != height)) trouble = "the picture changes size during the recording";
                width = w;
                height = h;
            }
        }
        if (watch.event) watch.event(e);
    });
    struct Unsubscribe {
        zm::EventBus& bus;
        zm::EventBus::SubscriptionId id;
        ~Unsubscribe() { bus.unsubscribe("plugin_event", id); }
    } unsubscribe{bus, sub};

    zm::PluginManager pm;
    const auto named = [&kinds](const auto& f) {
        return [&kinds, &f](size_t stage, const zm_frame_hdr_t& hdr) { if (f) f(kinds[stage], hdr); };
    };
    pm.setOffline(named(watch.seen), named(watch.checked));
    std::string error;
    if (!pm.loadPipeline(loader.getPipeline(), &error)) fail(error);
    if (!pm.startAll(&error)) {
        pm.stopAll();
        fail(error);
    }
    if (!pm.failedPlugins().empty()) {
        const auto name = pm.failedPlugins().front();
        pm.stopAll();
        fail(name + " did not start");
    }
    {
        std::unique_lock<std::mutex> lock(mutex);
        ended.wait(lock, [&] { return done; });
    }
    pm.stopAll();
    if (!trouble.empty()) fail(trouble);
}

json capture(const std::string& file) {
    return {{"path", file}, {"stream_id", 0}, {"loop", false}, {"realtime", false}, {"forward_audio", false}};
}
json decode(const Job& job, const char* format, int w, int h) {
    return {{"output_format", format}, {"threads", std::min(job.threads, 8)}, {"stream_filter", {0}},
            {"flush_on_stop", true}, {"scale", std::to_string(w) + "x" + std::to_string(h)}};
}
// Encoders and 4:2:0 want even sizes.
int even(int n) { return std::max(2, n & ~1); }

// ---- the first pass ----------------------------------------------------------

struct Scanned {
    Scan scan;
    std::map<std::string, std::vector<bool>> checked;   // by detector
    json models = json::object();                       // what made the looks, as models() gives it
    int64_t source_bytes = 0;
};

const std::map<std::string, Kind> kLabels = {
    {"person", Kind::Person},   {"car", Kind::Vehicle},  {"truck", Kind::Vehicle}, {"bus", Kind::Vehicle},
    {"train", Kind::Vehicle},   {"boat", Kind::Vehicle}, {"motorcycle", Kind::Cycle}, {"motorbike", Kind::Cycle},
    {"bicycle", Kind::Cycle}};

// The detectors a job needs. Faces also count when people are covered: a face
// can show where no body was found.
std::set<std::string> detectors(const Job& job) {
    std::set<std::string> kinds{"detect_onnx"};
    if (job.face.is_object()) kinds.insert("recognize_face");
    if (job.plate.is_object() && job.choice.plates) kinds.insert("lpr");
    return kinds;
}

// Loads the object model once by itself: a model that can't be used must say why
// before the long pass, and which kind it is decides the scores that count.
std::string object_model_format(const Job& job) {
    std::string format, error = "the object detection model did not load";
    std::mutex mutex;
    Watch watch;
    watch.event = [&](const json& e) {
        if (e.value("type", std::string()) != "detector_loaded") return;
        std::lock_guard<std::mutex> lock(mutex);
        format = e.value("model_format", std::string());
        if (e.contains("error")) error = "the object detection model can't be used: " + e.value("error", std::string());
    };
    run_pipeline(node("capture_file", capture(job.input), json::array({node("detect_onnx", job.objects)})), watch);
    if (format.empty()) fail(error);
    return format;
}

void scan_with(const Job& job, const Recording& rec, const std::set<std::string>& kinds, Scanned& into, Report& report) {
    const int w = even(rec.width), h = even(rec.height);
    const auto sized = [&](json cfg) {
        cfg["frame_width"] = w;
        cfg["frame_height"] = h;
        cfg["stream_filter"] = {0};
        return cfg;
    };
    json stages = json::array();
    if (kinds.count("detect_onnx")) {
        json cfg = sized(job.objects);
        const std::string format = object_model_format(job);
        const Scores scores = scores_of(format);
        if (!cfg.contains("conf_threshold")) cfg["conf_threshold"] = scores.floor;
        into.models["objects"]["format"] = format;
        into.models["objects"]["lowest_score"] = std::round(cfg["conf_threshold"].get<double>() * 1000) / 1000;
        if (!cfg.contains("threads")) cfg["threads"] = job.threads;
        // A picture much larger than the model's input hides distant people.
        if (!cfg.contains("tiles")) cfg["tiles"] = std::max(w, h) > 2 * cfg.value("input_size", 640) ? 2 : 1;
        stages.push_back(node("detect_onnx", cfg, json::array({node("tracker", {{"det_high_thresh", scores.track}})})));
    }
    if (kinds.count("recognize_face")) stages.push_back(node("recognize_face", sized(job.face)));
    if (kinds.count("lpr")) {
        json cfg = job.plate;
        cfg["find_in"] = "frame";
        if (!cfg.contains("conf_threshold")) cfg["conf_threshold"] = 0.25;
        stages.push_back(node("lpr", cfg));
    }

    // A recording that starts between two keyframes can have times below zero.
    struct Found {
        int64_t pts;
        Look look;
    };
    std::mutex mutex;
    std::map<std::string, std::set<int64_t>> seen, checked;
    std::vector<Found> found;
    int64_t sent = 0, decoded = 0;
    const std::string first = *kinds.begin();
    Watch watch;
    watch.seen = [&](const std::string& kind, const zm_frame_hdr_t& hdr) {
        if (!kinds.count(kind)) return;
        std::lock_guard<std::mutex> lock(mutex);
        seen[kind].insert(static_cast<int64_t>(hdr.pts_usec));
        decoded += kind == first;
        size_t least = SIZE_MAX;
        for (const auto& k : kinds) least = std::min(least, seen[k].size());
        report.progress("scan", 0, 0.75, rec.frames > 0 ? static_cast<double>(least) / static_cast<double>(rec.frames) : 0);
    };
    watch.checked = [&](const std::string& kind, const zm_frame_hdr_t& hdr) {
        std::lock_guard<std::mutex> lock(mutex);
        checked[kind].insert(static_cast<int64_t>(hdr.pts_usec));
    };
    watch.event = [&](const json& e) {
        const std::string type = e.value("type", std::string());
        std::lock_guard<std::mutex> lock(mutex);
        if (type == "input_ended") sent = e.value("frames", int64_t{0});
        const char* list = type == "tracked_detection" ? "detections" : type == "face" ? "faces" : type == "lpr" ? "plates" : nullptr;
        if (!list || !e.contains(list)) return;
        for (const auto& d : e[list]) {
            Look l;
            if (type == "tracked_detection") {
                const auto kind = kLabels.find(d.value("label", std::string()));
                if (kind == kLabels.end()) continue;
                l.kind = kind->second;
                l.track = d.value("track_id", 0);
                l.score = d.value("confidence", 0.f);
            } else {
                l.kind = type == "face" ? Kind::Face : Kind::Plate;
                l.score = 1;
            }
            const auto b = d.at("bbox").get<std::vector<float>>();
            l.box = {b.at(0), b.at(1), b.at(2), b.at(3)};
            found.push_back({static_cast<int64_t>(e.value("pts_usec", uint64_t{0})), l});
        }
    };
    run_pipeline(node("capture_file", capture(job.input), json::array({node("decode_ffmpeg", decode(job, "rgb24", w, h), stages, 16)})),
                 watch);

    const auto& frames = seen[first];
    if (frames.empty()) fail("no picture in the recording can be decoded");
    if (decoded < static_cast<int64_t>(static_cast<double>(sent) * (1 - kMostUnchecked)))
        fail("only " + std::to_string(decoded) + " of " + std::to_string(sent) + " pictures can be decoded");
    Scan& scan = into.scan;
    const std::vector<int64_t> times(frames.begin(), frames.end());
    if (!scan.times.empty() && scan.times != times) fail("the recording changed since it was looked at");
    scan.times = times;
    scan.width = w;
    scan.height = h;
    const auto index = [&](int64_t pts) {
        return static_cast<int>(std::lower_bound(times.begin(), times.end(), pts) - times.begin());
    };
    for (const auto& kind : kinds) {
        auto& ok = into.checked[kind];
        ok.assign(times.size(), false);
        for (const int64_t pts : checked[kind]) ok[index(pts)] = true;
        const auto missed = std::count(ok.begin(), ok.end(), false);
        if (missed == static_cast<int64_t>(times.size()))
            fail(kind + " looked at none of the pictures; check its model");
        if (static_cast<double>(missed) > kMostUnchecked * static_cast<double>(times.size()))
            fail(kind + " could not look at " + std::to_string(missed) + " of " + std::to_string(times.size()) + " pictures");
    }
    for (auto& f : found) {
        f.look.frame = index(f.pts);
        if (f.look.frame < static_cast<int>(times.size())) scan.looks.push_back(f.look);
    }
    std::stable_sort(scan.looks.begin(), scan.looks.end(), [](const Look& a, const Look& b) { return a.frame < b.frame; });
}

// The scan is kept between a preview and its export, so that the numbers a
// person chose from still mean the same people.
void save_scan(const Scanned& s, const std::string& file) {
    json looks = json::array();
    for (const auto& l : s.scan.looks)
        looks.push_back({l.frame, static_cast<int>(l.kind), l.track, l.box.x, l.box.y, l.box.w, l.box.h, l.score});
    const json j = {{"version", 2}, {"source_bytes", s.source_bytes}, {"width", s.scan.width}, {"height", s.scan.height},
                    {"times", s.scan.times}, {"checked", s.checked}, {"models", s.models}, {"looks", std::move(looks)}};
    std::ofstream out(file);
    out << j.dump();
    out.close();
    if (!out) fail("the scan can't be saved");
}

Scanned load_scan(const std::string& file) {
    std::ifstream in(file);
    if (!in) fail("the preview's scan is gone; make a new preview");
    const json j = json::parse(in);
    if (j.at("version") != 2) fail("the preview is from another version; make a new preview");
    Scanned s;
    s.source_bytes = j.at("source_bytes");
    s.scan.width = j.at("width");
    s.scan.height = j.at("height");
    s.scan.times = j.at("times").get<std::vector<int64_t>>();
    s.models = j.at("models");
    s.checked = j.at("checked").get<std::map<std::string, std::vector<bool>>>();
    for (const auto& [kind, ok] : s.checked)
        if (ok.size() != s.scan.times.size()) fail("the preview's scan is damaged; make a new preview");
    for (const auto& l : j.at("looks")) {
        const int frame = l.at(0), kind = l.at(1);
        if (frame < 0 || frame >= static_cast<int>(s.scan.times.size()) || kind < 0 || kind > static_cast<int>(Kind::Plate))
            fail("the preview's scan is damaged; make a new preview");
        s.scan.looks.push_back({frame, static_cast<Kind>(kind), l.at(2), {l.at(3), l.at(4), l.at(5), l.at(6)}, l.at(7), 0});
    }
    return s;
}

// ---- preview -----------------------------------------------------------------

void hide_regions(const Job& job, uint8_t* rgb, int w, int h) {
    for (const auto& region : job.regions) {
        std::vector<zm::privacy::Pt> poly;
        for (const auto& p : region) poly.push_back({p.at(0).get<float>() * w / 100, p.at(1).get<float>() * h / 100});
        zm::privacy::black_region(rgb, w, h, 3, poly);
    }
}

json preview(const Job& job, Scan& scan, const std::vector<Track>& tracks, Report& report) {
    auto chosen = preview_frames(scan, tracks, job.preview_frames);
    // Nobody to choose from: still show what the recording looks like.
    if (chosen.empty()) chosen.push_back({static_cast<int>(scan.times.size() / 2), {}});
    std::map<int, std::vector<const Look*>> on;
    for (const auto& l : scan.looks)
        if (l.kind != Kind::Face && l.kind != Kind::Plate) on[l.frame].push_back(&l);

    json frames = json::array();
    std::map<int, std::vector<std::string>> shown;
    size_t next = 0;
    read_pictures(job.input, [&](const Picture& p) {
        if (p.pts_usec < scan.times[chosen[next].first]) return true;
        std::vector<uint8_t> rgb, jpeg;
        int w = 0, h = 0;
        if (!p.rgb(1600, rgb, w, h)) fail("a preview picture can't be made");
        hide_regions(job, rgb.data(), w, h);
        const float sx = static_cast<float>(w) / static_cast<float>(scan.width), sy = static_cast<float>(h) / static_cast<float>(scan.height);
        const std::string file = "frame-" + std::to_string(next + 1) + ".jpg";
        json here = json::array();
        const int line = std::max(2, w / 500), text = std::max(2, w / 300);
        // Those without a number first, so a number is never drawn over.
        for (const bool numbered : {false, true}) {
            for (const Look* l : on[chosen[next].first]) {
                if ((l->number > 0) != numbered) continue;
                const int x = static_cast<int>(l->box.x * sx), y = static_cast<int>(l->box.y * sy);
                const int bw = static_cast<int>(l->box.w * sx), bh = static_cast<int>(l->box.h * sy);
                zm::overlay::draw_rect(rgb.data(), w, h, x, y, bw, bh, numbered ? 255 : 150, numbered ? 220 : 150, numbered ? 0 : 150, line);
                if (!numbered) continue;
                const std::string n = std::to_string(l->number);
                const int tw = (static_cast<int>(n.size()) * 6 + 1) * text, th = 9 * text;
                const int tx = std::clamp(x, 0, std::max(0, w - tw)), ty = std::clamp(y - th, 0, std::max(0, h - th));
                zm::overlay::draw_rect(rgb.data(), w, h, tx, ty, tw, th, 0, 0, 0, th);   // thick enough to fill
                zm::overlay::draw_text(rgb.data(), w, h, tx + text, ty + text, n, 255, 220, 0, text);
                shown[l->number].push_back(file);
                const auto pc = [](double v, int of) { return std::round(v / of * 1000) / 10; };
                here.push_back({{"number", l->number}, {"box", {pc(l->box.x, scan.width), pc(l->box.y, scan.height),
                                                               pc(l->box.w, scan.width), pc(l->box.h, scan.height)}}});
            }
        }
        if (!zm::img::encode_rgb24_to_jpeg(rgb.data(), w, h, jpeg)) fail("a preview picture can't be made");
        std::ofstream out(fs::path(job.output_dir) / file, std::ios::binary);
        out.write(reinterpret_cast<const char*>(jpeg.data()), static_cast<std::streamsize>(jpeg.size()));
        out.close();
        if (!out) fail("a preview picture can't be saved");
        frames.push_back({{"file", file}, {"seconds", scan.seconds(0, chosen[next].first)}, {"width", w}, {"height", h}, {"tracks", here}});
        ++next;
        report.progress("preview", 0.75, 1, static_cast<double>(next) / static_cast<double>(chosen.size()));
        return next < chosen.size();
    });
    if (next < chosen.size()) fail("a preview picture can't be read");

    json list = json::array();
    for (const auto& t : tracks)
        list.push_back({{"number", t.number}, {"kind", t.kind == Kind::Person ? "person" : t.kind == Kind::Cycle ? "cycle" : "vehicle"},
                        {"from_seconds", scan.seconds(0, t.first)}, {"to_seconds", scan.seconds(0, t.last)},
                        {"frames", shown[t.number]}});
    return {{"frames", frames}, {"tracks", list}};
}

// ---- the second pass ---------------------------------------------------------

struct Masked {
    std::string file;
    int64_t frames = 0;
};

Masked mask(const Job& job, const Scan& scan, const std::vector<Cover>& plan, const fs::path& work, Report& report) {
    json frames = json::array();
    for (size_t f = 0; f < plan.size(); ++f) {
        json one = {{"pts_usec", scan.times[f]}};
        if (plan[f].all) one["all"] = true;
        else {
            json boxes = json::array();
            for (const auto& b : plan[f].boxes) boxes.push_back({b.x, b.y, b.w, b.h});
            one["boxes"] = std::move(boxes);
        }
        frames.push_back(std::move(one));
    }
    const std::string plan_file = (work / "plan.json").string();
    std::ofstream out(plan_file);
    out << json{{"frame_w", scan.width}, {"frame_h", scan.height}, {"frames", std::move(frames)}}.dump();
    out.close();
    if (!out) fail("the plan can't be saved");

    const int w = scan.width, h = scan.height;
    // At 25 frames a second; a slower recording uses less.
    const auto bitrate = std::max<int64_t>(4000000, static_cast<int64_t>(w) * h * 5 / 2);
    const json store = {{"mode", "continuous"}, {"root", (work / "video").string()}, {"stream_filter", {1}}, {"max_secs", 1 << 30}};
    const json encode = {{"frame_width", w}, {"frame_height", h}, {"output_stream_id", 1}, {"bitrate", bitrate}};
    json cover = {{"plan", plan_file}, {"units", "percent"}, {"regions", job.regions}, {"stream_filter", {0}}};
    if (job.style == "pixelate") {
        // Large blocks: about four across a face that fills a sixth of the picture.
        cover["mode"] = "pixelate";
        cover["blur_size"] = std::max(16, std::max(w, h) / 24);
    }

    std::mutex mutex;
    int64_t masked = 0;
    std::vector<json> clips;
    Watch watch;
    watch.seen = [&](const std::string& kind, const zm_frame_hdr_t&) {
        if (kind != "privacy_mask") return;
        std::lock_guard<std::mutex> lock(mutex);
        ++masked;
        report.progress("mask", 0.75, 0.93, static_cast<double>(masked) / static_cast<double>(scan.times.size()));
    };
    watch.event = [&](const json& e) {
        if (e.value("event", std::string()) != "EventClip") return;
        std::lock_guard<std::mutex> lock(mutex);
        clips.push_back(e);
    };
    run_pipeline(node("capture_file", capture(job.input), json::array({
                     node("decode_ffmpeg", decode(job, "yuv420p", w, h), json::array({
                         node("privacy_mask", cover, json::array({
                             node("encode_ffmpeg", encode, json::array({node("store", store, json::array(), 64)}))}))}), 16)})),
                 watch);
    if (clips.size() != 1) fail(clips.empty() ? "the masked video could not be encoded" : "the masked video is in more than one piece");
    if (const auto why = clips[0].value("error", std::string()); !why.empty()) fail("the masked video is cut short: " + why);
    const auto written = clips[0].value("frames", int64_t{0});
    if (written != masked) fail("only " + std::to_string(written) + " of " + std::to_string(masked) + " masked pictures were written");
    return {clips[0].at("path"), written};
}

// Read the finished copy back: each picture must be there, at its time, and
// dark where the plan covers it.
void verify(const Job& job, const std::string& file, int64_t frames, const Scan& scan, const std::vector<Cover>& plan, Report& report) {
    std::vector<std::vector<zm::privacy::Pt>> regions;
    for (const auto& region : job.regions) {
        auto& poly = regions.emplace_back();
        for (const auto& p : region) poly.push_back({p.at(0).get<float>() * scan.width / 100, p.at(1).get<float>() * scan.height / 100});
    }
    int64_t n = 0;
    read_pictures(file, [&](const Picture& p) {
        if (p.width != scan.width || p.height != scan.height) fail("the copy has another size than planned");
        const int64_t at = p.pts_usec + scan.times[0];
        auto it = std::lower_bound(scan.times.begin(), scan.times.end(), at - 2000);
        if (it == scan.times.end() || std::abs(*it - at) > 2000) fail("a picture of the copy has another time than planned");
        const Cover& c = plan[it - scan.times.begin()];
        size_t looked = 0, bright = 0;
        // Compression softens the edge of a box, so look a little inside it.
        const auto look = [&](const Box& b, const auto& inside) {
            constexpr int kEdge = 6;
            for (int y = static_cast<int>(b.y) + kEdge; y < static_cast<int>(b.bottom()) - kEdge; y += 4)
                for (int x = static_cast<int>(b.x) + kEdge; x < static_cast<int>(b.right()) - kEdge; x += 4) {
                    if (!inside(x, y)) continue;
                    ++looked;
                    bright += p.luma[static_cast<size_t>(y) * p.stride + x] > 48;
                }
        };
        const auto always = [](int, int) { return true; };
        const auto dark = [&](const Box& b, const auto& inside) {
            looked = bright = 0;
            look(b, inside);
            if (bright * 50 > looked) fail("the copy shows something that should be covered, at " +
                                           std::to_string(static_cast<double>(p.pts_usec) / 1e6) + " seconds");
        };
        const Box whole{0, 0, static_cast<float>(scan.width), static_cast<float>(scan.height)};
        if (c.all) dark(whole, always);
        else if (job.style == "solid") {
            for (const auto& b : c.boxes) dark(b, always);
            for (const auto& poly : regions)
                dark(whole, [&](int x, int y) {
                    // Well inside: the corners of a small square around the point are in too.
                    for (const int d : {-6, 6})
                        if (!zm::privacy::point_in_polygon(poly, static_cast<float>(x + d), static_cast<float>(y)) ||
                            !zm::privacy::point_in_polygon(poly, static_cast<float>(x), static_cast<float>(y + d))) return false;
                    return true;
                });
        }
        ++n;
        report.progress("verify", 0.95, 1, static_cast<double>(n) / static_cast<double>(frames));
        return true;
    });
    if (n != frames) fail("the copy has " + std::to_string(n) + " pictures instead of " + std::to_string(frames));
}

// ---- what the job records ----------------------------------------------------

json model_facts(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) fail("the model " + fs::path(path).filename().string() + " can't be read");
    zm::Sha256 sum;
    std::string block(1 << 20, '\0');
    while (in.read(block.data(), static_cast<std::streamsize>(block.size())) || in.gcount() > 0) {
        sum.update(reinterpret_cast<const uint8_t*>(block.data()), static_cast<size_t>(in.gcount()));
        if (!in) break;
    }
    std::string hex;
    for (const uint8_t byte : sum.digest()) {
        char two[3];
        std::snprintf(two, sizeof two, "%02x", byte);
        hex += two;
    }
    return {{"file", fs::path(path).filename().string()}, {"sha256", hex}};
}

json models(const Job& job, const std::set<std::string>& kinds) {
    json out = {{"objects", model_facts(job.objects.at("model_path"))}};
    if (kinds.count("recognize_face")) out["faces"] = model_facts(job.face.at("detector_model_path"));
    if (kinds.count("lpr")) out["plates"] = model_facts(job.plate.at("detector_model_path"));
    return out;
}

json run(const Job& job, Report& report) {
    const Recording rec = probe(job.input);
    if (rec.turned) fail("a player turns or flips this recording before it shows it, which can't be redacted yet");
    fs::create_directories(job.output_dir);
    const auto bytes = static_cast<int64_t>(fs::file_size(job.input));

    Scanned s;
    if (job.task == "export" && !job.scan_file.empty()) {
        s = load_scan(job.scan_file);
        if (s.source_bytes != bytes) fail("the recording changed since the preview; make a new preview");
    }
    s.source_bytes = bytes;
    const auto needed = detectors(job);
    const json used = models(job, needed);
    for (const auto& [what, model] : used.items()) {
        if (s.models.contains(what) && (s.models[what]["file"] != model["file"] || s.models[what]["sha256"] != model["sha256"]))
            fail("the detection model changed since the preview; make a new preview");
        s.models[what].update(model);
    }
    std::set<std::string> missing;
    for (const auto& k : needed)
        if (!s.checked.count(k)) missing.insert(k);
    if (!missing.empty()) scan_with(job, rec, missing, s, report);
    s.scan.checked.assign(s.scan.times.size(), true);
    for (const auto& k : needed)
        for (size_t f = 0; f < s.scan.times.size(); ++f)
            if (!s.checked[k][f]) s.scan.checked[f] = false;

    Rules rules;
    const Scores scores = scores_of(s.models["objects"].value("format", std::string()));
    rules.number_score = scores.named;
    rules.kept_score = scores.sure;
    const auto tracks = number_tracks(s.scan, rules);
    json models_used = json::object();
    for (const auto& [what, model] : used.items()) models_used[what] = s.models[what];
    json result = {{"models", models_used}, {"frames", s.scan.times.size()},
                   {"seconds", s.scan.seconds(0, static_cast<int>(s.scan.times.size()) - 1)},
                   {"unchecked_frames", std::count(s.scan.checked.begin(), s.scan.checked.end(), false)}};
    if (job.task == "preview") {
        if (!job.scan_file.empty()) save_scan(s, job.scan_file);
        result.update(preview(job, s.scan, tracks, report));
        return result;
    }

    for (const int n : job.choice.keep)
        if (n < 1 || n > static_cast<int>(tracks.size())) fail("there is no track " + std::to_string(n) + " to keep visible");
    Choice choice = job.choice;
    choice.plates_by_vehicle = choice.plates && !needed.count("lpr");
    const auto plan = plan_cover(s.scan, choice, rules);
    if (choice.keep.empty() && std::all_of(plan.begin(), plan.end(), [](const Cover& c) { return !c.all && c.boxes.empty(); }))
        fail("nothing to cover was found in the recording, so there is no copy");

    const fs::path work = fs::path(job.output_dir) / "work";
    fs::remove_all(work);
    fs::create_directories(work);
    const Masked masked = mask(job, s.scan, plan, work, report);
    report.progress("write", 0.93, 0.95, 0);
    const std::string file = write_copy(masked.file, job.input, job.sound, (work / "redacted").string());
    verify(job, file, masked.frames, s.scan, plan, report);
    // Only now does the copy get its name.
    const fs::path final_file = fs::path(job.output_dir) / fs::path(file).filename();
    fs::rename(file, final_file);
    fs::remove_all(work);

    int64_t whole = 0, some = 0;
    for (const auto& c : plan) {
        whole += c.all;
        some += !c.all && !c.boxes.empty();
    }
    result["file"] = final_file.filename().string();
    result["bytes"] = fs::file_size(final_file);
    result["frames"] = masked.frames;
    result["frames_covered_in_part"] = some;
    result["frames_covered_whole"] = whole;
    json kept = json::array();
    for (const int n : choice.keep) kept.push_back({{"number", n}, {"shown", std::round(100 * share_shown(s.scan, tracks[n - 1], plan)) / 100}});
    result["kept"] = std::move(kept);
    result["plates_covered_by"] = !choice.plates ? json() : json(choice.plates_by_vehicle ? "vehicle" : "plate");
    result["occupants_covered"] = choice.occupants && (choice.people || choice.faces);
    result["sound"] = job.sound && rec.sound;
    return result;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string arg = argc == 2 ? argv[1] : "";
    if (arg.empty() || arg == "--help" || arg == "-h") {
        std::cout << "Usage: zm-redact <job.json | ->\n"
                     "Makes a copy of a recording with people, faces, plates or vehicles covered, or a\n"
                     "preview to choose from. docs/Redacted_Export.md describes the job file.\n";
        return arg.empty() ? 64 : 0;
    }
    // The cameras on this machine come first.
    [[maybe_unused]] const int niceness = nice(10);
    Report report;
    Job job;
    try {
        std::ifstream file;
        if (arg != "-") {
            file.open(arg);
            if (!file) fail("the job file can't be opened");
        }
        job = read_job(arg == "-" ? std::cin : file);
        report.line({{"event", "done"}, {"result", run(job, report)}});
        return 0;
    } catch (const std::exception& e) {
        std::error_code ignored;
        if (!job.output_dir.empty()) fs::remove_all(fs::path(job.output_dir) / "work", ignored);
        report.line({{"event", "error"}, {"message", e.what()}});
        return 1;
    }
}
