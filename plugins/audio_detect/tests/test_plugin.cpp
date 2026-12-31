// Drives the built plugin through its C ABI with a stub host. The models in
// tests/data score each class by how loud that band of the spectrogram is.
#include "../../common/tests/loaded_plugin.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <tuple>
#include <vector>

extern "C" {
#include <libavcodec/codec_id.h>
}

using json = nlohmann::json;

namespace {

struct Host : LoadedPlugin {
    bool start(const json& cfg) { return load("audio_detect", cfg); }

    // What the capture says about a stream's sound before it sends any.
    void announce(uint32_t stream, int rate, int channels) {
        send({{"event", "StreamMetadata"}, {"media", "audio"}, {"stream_id", stream},
              {"codec_id", static_cast<int>(AV_CODEC_ID_PCM_S16LE)},
              {"sample_rate", rate}, {"channels", channels}, {"extradata", ""}});
    }

    // Packet number `p` of a tone: 20 ms of 16-bit PCM.
    void packet(uint32_t stream, double hz, int rate, int channels, int p) {
        const int per_packet = rate / 50;
        std::vector<uint8_t> buf(sizeof(zm_frame_hdr_t) + per_packet * channels * 2);
        zm_frame_hdr_t h{};
        h.stream_id = stream;
        h.hw_type = ZM_FRAME_COMPRESSED_AUDIO;
        h.bytes = static_cast<uint32_t>(buf.size() - sizeof h);
        h.pts_usec = static_cast<uint64_t>(p) * 20000;
        std::memcpy(buf.data(), &h, sizeof h);
        for (int i = 0; i < per_packet; ++i) {
            const auto v = static_cast<int16_t>(8000 * std::sin(2 * M_PI * hz * (p * per_packet + i) / rate));
            for (int c = 0; c < channels; ++c)
                std::memcpy(buf.data() + sizeof h + (i * channels + c) * 2, &v, 2);
        }
        plugin.on_frame(&plugin, buf.data(), buf.size());
    }

    void tone(double hz, int rate, int channels, double seconds) {
        announce(0, rate, channels);
        for (int p = 0; p < seconds * 50; ++p) packet(0, hz, rate, channels, p);
    }

    int logged(const std::string& text) const {
        int n = 0;
        for (auto at = log.find(text); at != std::string::npos; at = log.find(text, at + 1)) ++n;
        return n;
    }
};

json config(const std::string& input_type, const std::string& model) {
    return {{"model_path", std::string(TEST_DATA_DIR) + "/" + model}, {"input_type", input_type},
            {"window_sec", 1.0}, {"hop_sec", 1.0}, {"top_k", 1}};
}

}  // namespace

// 1 kHz is 1000 mel. 64 bands divide the 2840 mel up to 8 kHz, so band 22 is centred
// nearest to it; 128 bands put it in band 44.
TEST(AudioDetectPlugin, FeedsLogMelModelsOfEitherShape) {
    for (auto [model, bands, want] : {std::tuple{"loudest_band_3d.onnx", 64, "Crying"},
                                      std::tuple{"loudest_band_4d.onnx", 128, "Gasp"}}) {
        Host h;
        auto cfg = config("logmel", model);
        cfg["n_mels"] = bands;
        ASSERT_TRUE(h.start(cfg));
        h.tone(1000, 16000, 1, 2);
        ASSERT_EQ(h.published.size(), 2u) << h.log;
        EXPECT_EQ(h.published[0]["type"], "audio_event");
        EXPECT_EQ(h.published[0]["events"][0]["label"], want);
        EXPECT_EQ(h.forwarded, 100u);
    }
}

// G.711 cameras send 8 kHz, and nothing in the packets says so.
TEST(AudioDetectPlugin, UsesTheSampleRateAndChannelsTheCaptureGives) {
    for (int channels : {1, 2}) {
        Host h;
        ASSERT_TRUE(h.start(config("logmel", "loudest_band_3d.onnx")));
        h.tone(1000, 8000, channels, 2.1);   // the resampler holds back a few samples
        ASSERT_EQ(h.published.size(), 2u) << channels << " channel(s)\n" << h.log;
        EXPECT_EQ(h.published[0]["events"][0]["label"], "Crying");
    }
}

// Class 22 of AudioSet's 527, which the plugin names when the config doesn't.
TEST(AudioDetectPlugin, CedModelGetsItsSpectrogram) {
    Host h;
    ASSERT_TRUE(h.start(config("ced", "loudest_band_3d.onnx")));
    h.tone(1000, 16000, 1, 2);
    ASSERT_EQ(h.published.size(), 2u) << h.log;
    EXPECT_EQ(h.published[0]["events"][0]["label"], "Crying");
    // The band's mean level from CED's own feature extractor, in decibels.
    EXPECT_NEAR(h.published[0]["events"][0]["confidence"].get<double>(), 30.41, 0.01);
}

// 128 bands divide the 3505 mel up to 15 kHz, so 1 kHz is in band 36. The model fixes
// these settings, so a form that sends every default cannot break them.
TEST(AudioDetectPlugin, EfficientAtModelGetsItsSpectrogramWhateverTheConfigSays) {
    Host h;
    auto cfg = config("efficientat", "loudest_band_4d.onnx");
    cfg.update({{"sample_rate", 16000}, {"n_fft", 512}, {"n_mels", 64}, {"hop_length", 160}, {"fmax", 0}});
    ASSERT_TRUE(h.start(cfg));
    h.tone(1000, 16000, 1, 9.9);
    EXPECT_TRUE(h.published.empty());   // on less than 10 s it reports noise at confidence 1.0
    h.tone(1000, 16000, 1, 0.2);
    ASSERT_EQ(h.published.size(), 1u) << h.log;
    EXPECT_EQ(h.published[0]["events"][0]["label"], "Rapping");
}

TEST(AudioDetectPlugin, NamesClassesFromTheConfigWhenItHasLabels) {
    Host h;
    auto cfg = config("ced", "loudest_band_3d.onnx");
    cfg["labels"] = json::array({"only one name"});
    ASSERT_TRUE(h.start(cfg));
    h.tone(1000, 16000, 1, 1);
    ASSERT_EQ(h.published.size(), 1u) << h.log;
    EXPECT_EQ(h.published[0]["events"][0]["label"], "class_22");
}

TEST(AudioDetectPlugin, AWindowTooShortForOneSpectrumIsLengthened) {
    Host h;
    auto cfg = config("ced", "loudest_band_3d.onnx");
    cfg["window_sec"] = 0.001;
    ASSERT_TRUE(h.start(cfg));
    h.tone(1000, 16000, 1, 1);
    EXPECT_FALSE(h.published.empty()) << h.log;
}

// The loudest_band models with the name of band 22, the loudest at 1 kHz, changed.
json namedBand22(const std::string& name) {
    auto cfg = config("ced", "loudest_band_3d.onnx");
    cfg["labels"] = json::array();
    for (int i = 0; i < 64; ++i) cfg["labels"].push_back(i == 22 ? name : "band " + std::to_string(i));
    return cfg;
}

TEST(AudioDetectPlugin, SilenceIsNotReportedUnlessAskedFor) {
    for (bool wanted : {false, true}) {
        Host h;
        auto cfg = namedBand22("Silence");
        cfg["conf_threshold"] = 30.0;   // decibels here; only band 22 is this loud
        if (wanted) cfg["ignore"] = json::array();
        ASSERT_TRUE(h.start(cfg));
        h.tone(1000, 16000, 1, 1);
        ASSERT_EQ(h.published.size(), wanted ? 1u : 0u) << h.log;
        if (wanted) EXPECT_EQ(h.published[0]["events"][0]["label"], "Silence");
    }
}

TEST(AudioDetectPlugin, AnIgnoredSoundLeavesRoomForTheNextBest) {
    Host h;
    auto cfg = namedBand22("Silence");   // top_k is 1
    ASSERT_TRUE(h.start(cfg));
    h.tone(1000, 16000, 1, 1);
    ASSERT_EQ(h.published.size(), 1u) << h.log;
    ASSERT_EQ(h.published[0]["events"].size(), 1u);
    EXPECT_EQ(h.published[0]["events"][0]["label"], "band 21");
}

TEST(AudioDetectPlugin, WarnsOnceAboutAnIgnoredNameTheModelDoesNotHave) {
    Host h;
    auto cfg = config("ced", "loudest_band_3d.onnx");
    cfg["ignore"] = {"Crying", "Scilence"};
    ASSERT_TRUE(h.start(cfg));
    h.tone(1000, 16000, 1, 2);
    EXPECT_EQ(h.logged("Scilence"), 1) << h.log;
    EXPECT_EQ(h.logged("Crying"), 0) << h.log;
    for (const auto& e : h.published) EXPECT_NE(e["events"][0]["label"], "Crying");
}

// Nobody asked for Silence to be ignored, so there is nothing to correct.
TEST(AudioDetectPlugin, DoesNotWarnThatAModelHasNoSilence) {
    Host h;
    ASSERT_TRUE(h.start(namedBand22("a tone")));
    h.tone(1000, 16000, 1, 1);
    EXPECT_EQ(h.published.size(), 1u);
    EXPECT_EQ(h.logged("Silence"), 0) << h.log;
}

// Main and sub stream of one camera, both with sound.
TEST(AudioDetectPlugin, ListensToOneStreamWhenTwoCarrySound) {
    Host h;
    ASSERT_TRUE(h.start(config("ced", "loudest_band_3d.onnx")));
    h.announce(1, 16000, 1);
    h.announce(0, 8000, 1);
    for (int p = 0; p < 100; ++p) {
        h.packet(1, 1000, 16000, 1, p);
        h.packet(0, 3000, 8000, 1, p);
    }
    ASSERT_EQ(h.published.size(), 2u) << h.log;   // 2 s of sound, a 1 s window
    for (const auto& e : h.published) {
        EXPECT_EQ(e["stream_id"], 1);
        EXPECT_EQ(e["events"][0]["label"], "Crying");
    }
    EXPECT_EQ(h.logged("both carry sound"), 1) << h.log;
    EXPECT_EQ(h.forwarded, 200u);
}

TEST(AudioDetectPlugin, DecodesTheChosenStreamWithItsOwnSettings) {
    Host h;
    auto cfg = config("ced", "loudest_band_3d.onnx");
    cfg["audio_stream_id"] = 0;
    ASSERT_TRUE(h.start(cfg));
    h.announce(0, 16000, 1);
    h.announce(1, 8000, 1);
    for (int p = 0; p < 100; ++p) {
        h.packet(1, 3000, 8000, 1, p);
        h.packet(0, 1000, 16000, 1, p);
    }
    ASSERT_EQ(h.published.size(), 2u) << h.log;
    EXPECT_EQ(h.published[0]["stream_id"], 0);
    EXPECT_EQ(h.published[0]["events"][0]["label"], "Crying");
    EXPECT_EQ(h.logged("both carry sound"), 0) << h.log;   // the config already chose
}

// The stream in use goes away. The other one is not there from the start, so what the
// capture says about it comes long after the first decoder opened.
TEST(AudioDetectPlugin, MovesOnWhenItsStreamHasBeenQuietForThirtySeconds) {
    Host h;
    ASSERT_TRUE(h.start(config("ced", "loudest_band_3d.onnx")));
    const auto second = [&](uint32_t stream, double hz, int rate, int at) {
        for (int p = 0; p < 50; ++p) h.packet(stream, hz, rate, 1, at * 50 + p);
    };
    const auto heard = [&](uint32_t stream) {
        return std::count_if(h.published.begin(), h.published.end(), [&](const json& e) { return e["stream_id"] == stream; });
    };
    h.announce(0, 8000, 1);
    for (int t = 0; t < 5; ++t) second(0, 1000, 8000, t);
    const auto first = heard(0);
    EXPECT_GE(first, 4);   // the resampler holds back a few samples

    h.announce(1, 16000, 1);
    for (int t = 5; t < 34; ++t) second(1, 1000, 16000, t);
    EXPECT_EQ(heard(1), 0) << h.log;
    for (int t = 34; t < 45; ++t) second(1, 1000, 16000, t);
    EXPECT_GE(heard(1), 9) << h.log;
    EXPECT_EQ(h.published.back()["events"][0]["label"], "Crying");   // with its own sample rate
    EXPECT_EQ(h.logged("moving to stream 1"), 1) << h.log;

    // The first stream is back. Both work, so it stays where it is.
    const auto before = heard(1);
    for (int t = 45; t < 145; ++t) { second(0, 1000, 8000, t); second(1, 1000, 16000, t); }
    EXPECT_EQ(heard(0), first) << h.log;
    EXPECT_EQ(heard(1), before + 100);
    EXPECT_EQ(h.logged("moving to stream"), 1) << h.log;
}

TEST(AudioDetectPlugin, NeverLeavesTheStreamTheConfigNames) {
    Host h;
    auto cfg = config("ced", "loudest_band_3d.onnx");
    cfg["audio_stream_id"] = 0;
    ASSERT_TRUE(h.start(cfg));
    h.announce(0, 16000, 1);
    h.announce(1, 16000, 1);
    h.packet(0, 1000, 16000, 1, 0);
    for (int p = 0; p < 60 * 50; ++p) h.packet(1, 1000, 16000, 1, p);
    EXPECT_TRUE(h.published.empty()) << h.log;
}
