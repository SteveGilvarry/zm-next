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
// the finished copy is read back twice: check_copy.hpp compares its pixels with the
// plan, and the detector looks through a sample of it for anyone the plan missed.
//
// Nothing that looks redacted may leave here unless it is. Every doubt is an
// error, and an error leaves no copy behind.

#include "redact/check_copy.hpp"
#include "redact/model_classes.hpp"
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
#include <csignal>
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
#include <thread>
#include <unistd.h>
#include <vector>

using nlohmann::json;
namespace fs = std::filesystem;
using namespace zm::redact;

namespace {

constexpr double kMostUnchecked = 0.1;   // of the frames, before the job fails
constexpr const char* kTurned = "a player turns or flips this recording before it shows it, which can't be redacted yet";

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
    // False when it could not be written.
    bool line(const json& j) {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::fprintf(out_, "%s\n", j.dump(-1, ' ', false, json::error_handler_t::replace).c_str()) >= 0 &&
               std::fflush(out_) == 0;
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
// could not be read to its end or a plugin did not start. Without `all` it only
// starts the plugins and stops them.
void run_pipeline(const json& tree, const Watch& watch, bool all = true) {
    zm::PipelineLoader loader("");
    if (!loader.loadText(json{{"name", "redact"}, {"root", true}, {"plugins", json::array({tree})}}.dump()))
        fail("the pipeline can't be built");
    std::vector<std::string> kinds;
    for (const auto& p : loader.getPipeline()) kinds.push_back(fs::path(p.path).stem().string());

    std::mutex mutex;
    std::condition_variable ended;
    bool done = false;
    std::string trouble, format;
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
                // Before scaling: the decoder makes every picture the same size.
                const int w = e.value("source_width", 0), h = e.value("source_height", 0);
                if (width && (w != width || h != height)) format = "the picture changes size during the recording";
                else if (e.value("turned", false)) format = kTurned;
                width = w;
                height = h;
                if (!format.empty()) ended.notify_all();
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
    if (all) {
        std::unique_lock<std::mutex> lock(mutex);
        ended.wait(lock, [&] { return done || !format.empty(); });
    }
    pm.stopAll();
    if (!format.empty()) fail(format);
    if (all && !trouble.empty()) fail(trouble);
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
    int64_t lost = 0;                                   // pictures that could not be decoded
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
    run_pipeline(node("capture_file", capture(job.input), json::array({node("detect_onnx", job.objects)})), watch, false);
    if (format.empty()) fail(error);
    return format;
}

const std::vector<std::string> kCoco = {
    "person", "bicycle", "car", "motorcycle", "airplane", "bus", "train", "truck", "boat"};   // the first of 80
constexpr int kCocoClasses = 80;

// Makes sure that what the model calls class 0 is what we take it for. The file's own
// names count. The job can give them for a file that has none.
void name_classes(const Job& job, const std::string& format, json& cfg) {
    std::ifstream in(job.objects.at("model_path").get<std::string>(), std::ios::binary);
    const ModelClasses model = model_classes(in);
    const auto given = job.objects.value("class_names", std::vector<std::string>());
    const auto kind = [](const std::string& name) {
        const auto k = kLabels.find(name);
        return k == kLabels.end() ? -1 : static_cast<int>(k->second);
    };
    int count = 0;   // 0 when the file doesn't tell
    if (format == "yolox" && model.outputs.size() == 1 && model.outputs[0].size() == 3) count = static_cast<int>(model.outputs[0][2]) - 5;
    // RF-DETR's outputs are the boxes, 4 wide, and the classes with their gaps.
    if (format == "rf_detr")
        for (const auto& shape : model.outputs)
            if (shape.size() == 3 && shape[2] != 4) count = shape[2] == 91 ? kCocoClasses : static_cast<int>(shape[2]) - 1;
    if (!model.names.empty()) count = static_cast<int>(model.names.size());

    std::vector<std::string> names = model.names;
    if (!given.empty()) {
        if (count > 0 && static_cast<int>(given.size()) != count)
            fail("class_names has " + std::to_string(given.size()) + " names, but the object detection model has " + std::to_string(count) + " classes");
        for (size_t i = 0; i < names.size(); ++i)
            if (kind(names[i]) != kind(given[i]) && (kind(names[i]) >= 0 || kind(given[i]) >= 0))
                fail("class_names calls class " + std::to_string(i) + " " + given[i] + ", but the object detection model calls it " + names[i]);
        names = given;
    }
    if (names.empty()) {
        if (count > 0 && count != kCocoClasses)
            fail("the object detection model has " + std::to_string(count) + " classes and doesn't name them; set class_names");
        names = kCoco;
    } else {
        cfg["class_names"] = names;
    }
    const auto knows = [&](const char* name) { return std::find(names.begin(), names.end(), name) != names.end(); };
    if ((job.choice.people || job.choice.faces) && !knows("person")) fail("the object detection model doesn't find people");
    if ((job.choice.vehicles || job.choice.plates) && !knows("car")) fail("the object detection model doesn't find vehicles");
}

// What detect_onnx runs with, for a recording of this size.
json object_settings(const Job& job, const std::string& format, int w, int h) {
    json cfg = job.objects;
    name_classes(job, format, cfg);
    cfg["frame_width"] = w;
    cfg["frame_height"] = h;
    cfg["stream_filter"] = {0};
    if (!cfg.contains("threads")) cfg["threads"] = job.threads;
    // A picture much larger than the model's input hides distant people.
    if (!cfg.contains("tiles")) cfg["tiles"] = std::max(w, h) > 2 * cfg.value("input_size", 640) ? 2 : 1;
    return cfg;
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
        const std::string format = object_model_format(job);
        json cfg = object_settings(job, format, w, h);
        const Scores scores = scores_of(format);
        if (!cfg.contains("conf_threshold")) cfg["conf_threshold"] = scores.floor;
        into.models["objects"]["format"] = format;
        into.models["objects"]["lowest_score"] = std::round(cfg["conf_threshold"].get<double>() * 1000) / 1000;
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
        report.progress("scan", 0, 0.72, rec.frames > 0 ? static_cast<double>(least) / static_cast<double>(rec.frames) : 0);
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
    into.lost = std::max<int64_t>(0, sent - decoded);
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
// person chose from still mean the same people. Another version when the scan or
// number_tracks() changes: the same number could then be someone else.
constexpr int kScanVersion = 3;
void save_scan(const Scanned& s, const std::string& file) {
    json looks = json::array();
    for (const auto& l : s.scan.looks)
        looks.push_back({l.frame, static_cast<int>(l.kind), l.track, l.box.x, l.box.y, l.box.w, l.box.h, l.score});
    const json j = {{"version", kScanVersion}, {"source_bytes", s.source_bytes}, {"lost", s.lost}, {"width", s.scan.width}, {"height", s.scan.height},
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
    if (j.at("version") != kScanVersion) fail("the preview is from another version; make a new preview");
    Scanned s;
    s.source_bytes = j.at("source_bytes");
    s.lost = j.at("lost");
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
        report.progress("preview", 0.72, 1, static_cast<double>(next) / static_cast<double>(chosen.size()));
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

constexpr int kMostCopies = 3;      // made before the job fails, if the second look keeps finding someone
constexpr double kMostFound = 0.1;  // places where it may find someone, for each picture it looks at
constexpr double kMostOpen = 0.5;   // of a person the second look finds: the detector also sees people in black shapes

bool hides(const Choice& choice, Kind kind) {
    return kind == Kind::Person ? choice.people || choice.faces : choice.vehicles || (choice.plates && choice.plates_by_vehicle);
}

// Where the second look may find someone: under the cover, or on a kept one.
std::vector<Box> may_show(const Scan& scan, const Cover& cover, const std::vector<Box>& kept, const Rules& rules) {
    std::vector<Box> boxes = cover.boxes;
    const float least = rules.pad_least * static_cast<float>(scan.height);
    for (const Box& k : kept) {
        const float px = std::max(least, k.w * rules.pad), py = std::max(least, k.h * rules.pad);
        boxes.push_back({k.x - px, k.y - py, k.w + 2 * px, k.h + 2 * py});
    }
    return boxes;
}

struct Masked {
    std::string file;
    std::vector<int> pictures;   // which frame of the scan each one is, in order
    int block = 0;               // the size of pixelated blocks, 0 for solid cover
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
    std::ofstream saved(plan_file);
    saved << json{{"frame_w", scan.width}, {"frame_h", scan.height}, {"frames", std::move(frames)}}.dump();
    saved.close();
    if (!saved) fail("the plan can't be saved");

    const int w = scan.width, h = scan.height;
    // At 25 frames a second; a slower recording uses less.
    const auto bitrate = std::max<int64_t>(4000000, static_cast<int64_t>(w) * h * 5 / 2);
    const json store = {{"mode", "continuous"}, {"root", (work / "video").string()}, {"stream_filter", {1}}, {"max_secs", 1 << 30}, {"max_gap_secs", 1 << 30}};
    // The second look takes the pictures that need no other to be decoded: one a second.
    const double span = scan.seconds(0, static_cast<int>(scan.times.size()) - 1);
    const int gop = std::clamp(static_cast<int>(std::lround(span > 0 ? static_cast<double>(scan.times.size()) / span : 25)), 10, 50);
    const json encode = {{"frame_width", w}, {"frame_height", h}, {"output_stream_id", 1}, {"bitrate", bitrate}, {"gop", gop}};
    json cover = {{"plan", plan_file}, {"units", "percent"}, {"regions", job.regions}, {"stream_filter", {0}}};
    Masked out;
    if (job.style == "pixelate") {
        // Large blocks: about four across a face that fills a sixth of the picture.
        out.block = std::max(16, std::max(w, h) / 24) & ~1;
        cover["mode"] = "pixelate";
        cover["blur_size"] = out.block;
    }

    std::mutex mutex;
    std::set<int> all;
    std::vector<json> clips;
    bool known = true;
    Watch watch;
    watch.seen = [&](const std::string& kind, const zm_frame_hdr_t& hdr) {
        if (kind != "privacy_mask") return;
        const auto at = std::lower_bound(scan.times.begin(), scan.times.end(), static_cast<int64_t>(hdr.pts_usec));
        std::lock_guard<std::mutex> lock(mutex);
        known = known && at != scan.times.end() && *at == static_cast<int64_t>(hdr.pts_usec);
        out.pictures.push_back(static_cast<int>(at - scan.times.begin()));
        all.insert(out.pictures.back());
        report.progress("mask", 0.72, 0.9, static_cast<double>(all.size()) / static_cast<double>(scan.times.size()));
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
    if (!known || all.size() != scan.times.size()) fail("the recording changed since it was looked at");
    const auto written = clips[0].value("frames", int64_t{0});
    if (written != static_cast<int64_t>(out.pictures.size()))
        fail("only " + std::to_string(written) + " of " + std::to_string(out.pictures.size()) + " masked pictures were written");
    out.file = clips[0].at("path");
    return out;
}

// Read the finished copy back: each picture must be there, at its time, and
// covered where the plan covers it.
void verify(const Job& job, const std::string& file, const Masked& masked, const Scan& scan, const std::vector<Cover>& plan, Report& report) {
    std::vector<std::vector<zm::privacy::Pt>> zones;
    for (const auto& region : job.regions) {
        auto& poly = zones.emplace_back();
        for (const auto& p : region) poly.push_back({p.at(0).get<float>() * scan.width / 100, p.at(1).get<float>() * scan.height / 100});
    }
    CopyCheck check(scan, plan, masked.pictures, zones, masked.block);
    read_pictures(file, [&](const Picture& p) {
        check.look(p);
        report.progress("verify", 0.92, 0.96, static_cast<double>(check.seen()) / static_cast<double>(masked.pictures.size()));
        return true;
    });
    check.finish();
}

struct Second {
    int64_t pictures = 0;      // looked at
    std::vector<Look> found;   // in the open, and not on a kept one
};

// The plan can be wrong, and then a copy that follows it is too. So look for what must
// be hidden once more, in the finished copy: on a picture of every second, with the
// same detector.
Second look_again(const Job& job, const std::string& file, const fs::path& work, const Masked& masked, const Scan& scan,
                   const std::vector<Cover>& plan, const Choice& choice, const std::string& format, const Rules& rules, Report& report) {
    const std::string sample = (work / "sample.part").string();
    const std::vector<int> places = write_sample(file, sample);
    std::vector<std::vector<Box>> kept(scan.times.size());
    // Also a moment before and after: they show there too, where the first pass missed them.
    for (const auto& l : scan.looks)
        if (l.number > 0 && choice.keep.count(l.number))
            for (const int step : {-1, 1})
                for (int f = step < 0 ? l.frame : l.frame + 1; f >= 0 && f < static_cast<int>(kept.size()) &&
                                                                 std::abs(scan.seconds(l.frame, f)) <= rules.number_gap; f += step)
                    kept[f].push_back(l.box);

    std::mutex mutex;
    size_t checked = 0;
    std::vector<Look> found;
    Watch watch;
    watch.checked = [&](const std::string&, const zm_frame_hdr_t&) {
        std::lock_guard<std::mutex> lock(mutex);
        ++checked;
        report.progress("verify", 0.96, 1, static_cast<double>(checked) / static_cast<double>(places.size()));
    };
    watch.event = [&](const json& e) {
        if (e.value("type", std::string()) != "detection" || !e.contains("detections")) return;
        const auto second = static_cast<size_t>(std::llround(static_cast<double>(e.value("pts_usec", uint64_t{0})) / 1e6));
        if (second >= places.size() || places[second] >= static_cast<int>(masked.pictures.size())) return;
        const int frame = masked.pictures[places[second]];
        if (plan[frame].all) return;
        for (const auto& d : e["detections"]) {
            const auto kind = kLabels.find(d.value("label", std::string()));
            if (kind == kLabels.end() || !hides(choice, kind->second)) continue;
            const auto b = d.at("bbox").get<std::vector<float>>();
            const Box whole{b.at(0), b.at(1), b.at(2), b.at(3)};
            const Box box = kind->second == Kind::Person && !choice.people ? detail::head_of(whole) : whole;
            const double open = share_open(box, may_show(scan, plan[frame], kept[frame], rules));
            std::fprintf(stderr, "zm-redact: second look: %s %.2f at %.0f,%.0f, %.0f by %.0f on frame %d, %.0f%% of it in the open\n",
                         kind->first.c_str(), d.value("confidence", 0.f), box.x, box.y, box.w, box.h, frame, 100 * open);
            if (open <= kMostOpen) continue;
            std::lock_guard<std::mutex> lock(mutex);
            found.push_back({frame, kind->second, 0, whole, d.value("confidence", 0.f)});
        }
    };
    json cfg = object_settings(job, format, scan.width, scan.height);
    cfg["conf_threshold"] = rules.kept_score;
    const auto began = std::chrono::steady_clock::now();
    run_pipeline(node("capture_file", capture(sample), json::array({node("decode_ffmpeg", decode(job, "rgb24", scan.width, scan.height),
                                                                          json::array({node("detect_onnx", cfg)}), 16)})), watch);
    std::fprintf(stderr, "zm-redact: the second look took %.1f seconds\n",
                 std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
    // The detector can fail on a picture now and then, as in the first pass.
    if (!checked || static_cast<double>(places.size() - checked) > std::max(1.0, kMostUnchecked * static_cast<double>(places.size())))
        fail("the second look at the copy saw only " + std::to_string(checked) + " of " + std::to_string(places.size()) + " pictures");
    return {static_cast<int64_t>(checked), std::move(found)};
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
    if (rec.turned) fail(kTurned);
    fs::create_directories(job.output_dir);
    // An old copy must not pass for this job's.
    for (const char* ending : {".mp4", ".mkv"}) fs::remove(fs::path(job.output_dir) / (std::string("redacted") + ending));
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
                   {"unchecked_frames", std::count(s.scan.checked.begin(), s.scan.checked.end(), false)},
                   {"lost_frames", s.lost}};
    if (job.task == "preview") {
        if (!job.scan_file.empty()) save_scan(s, job.scan_file);
        result.update(preview(job, s.scan, tracks, report));
        return result;
    }

    for (const int n : job.choice.keep)
        if (n < 1 || n > static_cast<int>(tracks.size())) fail("there is no track " + std::to_string(n) + " to keep visible");
    Choice choice = job.choice;
    choice.plates_by_vehicle = choice.plates && !needed.count("lpr");
    auto plan = plan_cover(s.scan, choice, rules);
    if (std::all_of(plan.begin(), plan.end(), [](const Cover& c) { return !c.all && c.boxes.empty(); })) {
        if (choice.keep.empty()) fail("nothing to cover was found in the recording, so there is no copy");
        result["warning"] = "nothing is covered: what is kept is all that was found";
    }

    // Who the second look finds is covered too, in a new copy. A detector can see someone
    // in a thing that stands there or in the black shapes, so this is not always a person.
    // Many in different places mean that the plan is wrong.
    const fs::path work = fs::path(job.output_dir) / "work";
    const fs::path unchecked = work / "unchecked.part";   // it gets its name only when it has been checked
    Scan all = s.scan;
    Masked masked;
    std::string ending;
    int64_t added = 0;
    for (int copies = 1;; ++copies) {
        fs::remove_all(work);
        fs::create_directories(work);
        masked = mask(job, all, plan, work, report);
        report.progress("write", 0.9, 0.92, 0);
        ending = write_copy(masked.file, job.input, job.sound, unchecked.string());
        fs::remove(masked.file);
        verify(job, unchecked.string(), masked, all, plan, report);
        const Second second = look_again(job, unchecked.string(), work, masked, all, plan, choice,
                                         s.models["objects"].value("format", std::string()), rules, report);
        result["second_look_frames"] = second.pictures;
        if (second.found.empty()) break;
        std::vector<Box> places;
        for (const auto& l : second.found)
            if (std::none_of(places.begin(), places.end(), [&](const Box& p) { return iou(p, l.box) > 0.5f; })) places.push_back(l.box);
        if (copies == kMostCopies || static_cast<double>(places.size()) > std::max(1.0, kMostFound * static_cast<double>(second.pictures)))
            fail("the detector still finds someone or something to hide in the copy, at " +
                 std::to_string(all.seconds(0, second.found.front().frame)) + " seconds");
        add_found(all, second.found, 1);
        added += static_cast<int64_t>(places.size());
        plan = plan_cover(all, choice, rules);
    }
    result["second_look_found"] = added;
    const fs::path final_file = fs::path(job.output_dir) / ("redacted" + ending);
    fs::rename(unchecked, final_file);
    fs::remove_all(work);

    int64_t whole = 0, some = 0;
    for (const auto& c : plan) {
        whole += c.all;
        some += !c.all && !c.boxes.empty();
    }
    result["file"] = final_file.filename().string();
    result["bytes"] = fs::file_size(final_file);
    result["frames"] = masked.pictures.size();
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
    // Asked to stop: leave nothing half done behind. One thread takes the signal, so
    // that it may do more than a signal handler can.
    sigset_t stop;
    sigemptyset(&stop);
    for (const int sig : {SIGTERM, SIGINT, SIGHUP}) sigaddset(&stop, sig);
    pthread_sigmask(SIG_BLOCK, &stop, nullptr);
    std::mutex naming;
    fs::path work;
    std::thread([stop, &naming, &work] {
        int sig = 0;
        sigwait(&stop, &sig);
        std::lock_guard<std::mutex> lock(naming);
        std::error_code ignored;
        if (!work.empty()) fs::remove_all(work, ignored);
        _exit(128 + sig);
    }).detach();
    try {
        std::ifstream file;
        if (arg != "-") {
            file.open(arg);
            if (!file) fail("the job file can't be opened");
        }
        job = read_job(arg == "-" ? std::cin : file);
        {
            std::lock_guard<std::mutex> lock(naming);
            work = fs::path(job.output_dir) / "work";
        }
        const json result = run(job, report);
        if (report.line({{"event", "done"}, {"result", result}})) return 0;
        // Whoever asked will never know that it is there.
        if (result.contains("file")) fs::remove(fs::path(job.output_dir) / result["file"].get<std::string>());
        return 74;
    } catch (const std::exception& e) {
        std::error_code ignored;
        if (!job.output_dir.empty()) fs::remove_all(fs::path(job.output_dir) / "work", ignored);
        report.line({{"event", "error"}, {"message", e.what()}});
        return 1;
    }
}
