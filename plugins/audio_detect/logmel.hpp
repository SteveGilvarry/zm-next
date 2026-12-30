#pragma once

// Pure, dependency-free log-mel spectrogram front-end for audio_detect.
//
// YAMNet-style models take a raw waveform; modern AudioSet taggers (CED /
// EfficientAT / PaSST) take a LOG-MEL spectrogram. This header turns a mono float
// PCM window into a [n_mels, n_frames] log-mel feature so audio_detect can drive
// either model family. All parameters are configurable so the front-end can be
// matched to whatever model is loaded (n_fft / hop / n_mels / fmin / fmax / log).
// ced_config() and efficientat_config() are the exact settings of those two;
// tests/reference_mel.hpp holds what the authors' own code gives.
//
// Pipeline: Hann-windowed frames -> radix-2 FFT -> power spectrum -> triangular
// mel filterbank (HTK mel scale, optional Slaney area-normalization) -> log.
// No external FFT/DSP dependency (small iterative Cooley-Tukey FFT below).

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace zm::audio {

struct MelConfig {
    int sample_rate = 16000;
    int n_fft = 512;        // must be a power of two
    int hop_length = 160;
    int n_mels = 64;
    float fmin = 0.f;
    float fmax = 0.f;       // 0 => sample_rate / 2
    float log_offset = 1e-6f;
    bool log10 = false;     // false: natural log; true: 10*log10 (dB-ish)
    bool slaney = false;    // Slaney area-normalize the mel filters

    // What CED and EfficientAT need on top. Not in the plugin's own settings.
    int win_length = 0;            // window shorter than n_fft, centred in it; 0 => n_fft
    bool periodic_window = false;  // Hann over win_length, not win_length - 1
    bool center = false;           // frame f is centred on f*hop; the ends are mirrored
    float preemphasis = 0.f;       // y[i] = x[i+1] - preemphasis * x[i]
    bool mel_triangles = false;    // filter slopes are straight in mel (Kaldi), not in Hz
    float db_range = 0.f;          // raise values lower than this below the loudest; 0 => off
    float add = 0.f, scale = 1.f;  // result = (log + add) * scale
};

// torchaudio's MelSpectrogram and AmplitudeToDB(top_db=120), as in CED's
// feature_extraction_ced.py.
inline MelConfig ced_config() {
    MelConfig c;
    c.sample_rate = 16000;
    c.n_fft = 512;
    c.hop_length = 160;
    c.n_mels = 64;
    c.log10 = true;
    c.log_offset = 1e-10f;
    c.periodic_window = true;
    c.center = true;
    c.db_range = 120.f;
    return c;
}

// EfficientAT's models/preprocess.py (AugmentMelSTFT) as used for inference.
inline MelConfig efficientat_config() {
    MelConfig c;
    c.sample_rate = 32000;
    c.n_fft = 1024;
    c.win_length = 800;
    c.hop_length = 320;
    c.n_mels = 128;
    c.fmax = 15000.f;
    c.log_offset = 1e-5f;
    c.center = true;
    c.preemphasis = 0.97f;
    c.mel_triangles = true;
    c.add = 4.5f;
    c.scale = 0.2f;
    return c;
}

inline bool is_pow2(int n) { return n > 0 && (n & (n - 1)) == 0; }

inline float hz_to_mel(float hz) { return 2595.f * std::log10(1.f + hz / 700.f); }
inline float mel_to_hz(float mel) { return 700.f * (std::pow(10.f, mel / 2595.f) - 1.f); }

// In-place iterative radix-2 Cooley-Tukey FFT. re/im are size N (power of two).
inline void fft_pow2(std::vector<float>& re, std::vector<float>& im) {
    const size_t N = re.size();
    if (N < 2) return;
    // Bit-reversal permutation.
    for (size_t i = 1, j = 0; i < N; ++i) {
        size_t bit = N >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); }
    }
    for (size_t len = 2; len <= N; len <<= 1) {
        // In double: rounding piles up over the inner loop, and next to a loud sound
        // it reached the quietest bands.
        const double ang = -2.0 * M_PI / static_cast<double>(len);
        const double wr = std::cos(ang), wi = std::sin(ang);
        for (size_t i = 0; i < N; i += len) {
            double cwr = 1.0, cwi = 0.0;
            for (size_t k = 0; k < len / 2; ++k) {
                const size_t a = i + k, b = i + k + len / 2;
                const float ur = re[a], ui = im[a];
                const float vr = static_cast<float>(re[b] * cwr - im[b] * cwi);
                const float vi = static_cast<float>(re[b] * cwi + im[b] * cwr);
                re[a] = ur + vr; im[a] = ui + vi;
                re[b] = ur - vr; im[b] = ui - vi;
                const double ncwr = cwr * wr - cwi * wi;
                cwi = cwr * wi + cwi * wr;
                cwr = ncwr;
            }
        }
    }
}

class MelExtractor {
public:
    explicit MelExtractor(const MelConfig& cfg) : cfg_(cfg) {
        if (cfg_.fmax <= 0.f) cfg_.fmax = cfg_.sample_rate * 0.5f;
        nbins_ = cfg_.n_fft / 2 + 1;
        // Hann window.
        const int win = cfg_.win_length > 0 ? cfg_.win_length : cfg_.n_fft;
        const int start = (cfg_.n_fft - win) / 2;
        window_.assign(cfg_.n_fft, 0.f);
        for (int i = 0; i < win; ++i)
            window_[start + i] = 0.5f - 0.5f * std::cos(2.f * static_cast<float>(M_PI) * i /
                                                        (cfg_.periodic_window ? win : win - 1));
        build_filterbank();
    }

    int n_mels() const { return cfg_.n_mels; }
    bool valid() const { return is_pow2(cfg_.n_fft) && cfg_.n_mels > 0 && cfg_.hop_length > 0; }

    // Compute the log-mel of `x` (n samples). Returns row-major [n_mels, n_frames]
    // (mel-major); out_frames is set to n_frames (0 if the window is shorter than
    // one frame). Unless cfg.center, frame f spans [f*hop, f*hop + n_fft).
    std::vector<float> extract(const float* x, size_t n, int& out_frames) const {
        out_frames = 0;
        if (!valid() || !x) return {};
        std::vector<float> emphasised;
        if (cfg_.preemphasis != 0.f && n > 0) {
            emphasised.resize(--n);
            for (size_t i = 0; i < n; ++i) emphasised[i] = x[i + 1] - cfg_.preemphasis * x[i];
            x = emphasised.data();
        }
        const int len = static_cast<int>(n), pad = cfg_.center ? cfg_.n_fft / 2 : 0;
        if (cfg_.center ? len <= pad : len < cfg_.n_fft) return {};
        const int nf = 1 + (len + 2 * pad - cfg_.n_fft) / cfg_.hop_length;
        out_frames = nf;
        std::vector<float> mel(static_cast<size_t>(cfg_.n_mels) * nf, 0.f);
        std::vector<float> re(cfg_.n_fft), im(cfg_.n_fft), power(nbins_);
        for (int f = 0; f < nf; ++f) {
            const int base = f * cfg_.hop_length - pad;
            for (int i = 0; i < cfg_.n_fft; ++i) {
                int at = std::abs(base + i);              // mirrored before the start
                if (at >= len) at = 2 * (len - 1) - at;   // and past the end
                re[i] = x[at] * window_[i];
                im[i] = 0.f;
            }
            fft_pow2(re, im);
            for (int b = 0; b < nbins_; ++b) power[b] = re[b] * re[b] + im[b] * im[b];
            for (int m = 0; m < cfg_.n_mels; ++m) {
                float acc = 0.f;
                const auto& fb = filterbank_[m];
                for (int b = 0; b < nbins_; ++b) acc += fb[b] * power[b];
                acc += cfg_.log_offset;
                const float v = cfg_.log10 ? 10.f * std::log10(acc) : std::log(acc);
                mel[static_cast<size_t>(m) * nf + f] = (v + cfg_.add) * cfg_.scale;
            }
        }
        if (cfg_.db_range > 0.f) {
            const float floor = *std::max_element(mel.begin(), mel.end()) - cfg_.db_range;
            for (float& v : mel) v = std::max(v, floor);
        }
        return mel;
    }

    const std::vector<std::vector<float>>& filterbank() const { return filterbank_; }

private:
    void build_filterbank() {
        filterbank_.assign(cfg_.n_mels, std::vector<float>(nbins_, 0.f));
        const float melMin = hz_to_mel(cfg_.fmin), melMax = hz_to_mel(cfg_.fmax);
        std::vector<float> hz(cfg_.n_mels + 2);
        for (int i = 0; i < cfg_.n_mels + 2; ++i) {
            hz[i] = melMin + (melMax - melMin) * i / (cfg_.n_mels + 1);
            if (!cfg_.mel_triangles) hz[i] = mel_to_hz(hz[i]);
        }
        // With mel_triangles, every "hz" here is in mel.
        auto bin_hz = [&](int b) {
            const float f = b * static_cast<float>(cfg_.sample_rate) / cfg_.n_fft;
            return cfg_.mel_triangles ? hz_to_mel(f) : f;
        };
        for (int m = 0; m < cfg_.n_mels; ++m) {
            const float lo = hz[m], ctr = hz[m + 1], hi = hz[m + 2];
            for (int b = 0; b < nbins_; ++b) {
                const float fb_hz = bin_hz(b);
                float w = 0.f;
                if (fb_hz >= lo && fb_hz <= ctr && ctr > lo) w = (fb_hz - lo) / (ctr - lo);
                else if (fb_hz > ctr && fb_hz <= hi && hi > ctr) w = (hi - fb_hz) / (hi - ctr);
                filterbank_[m][b] = w;
            }
            if (cfg_.slaney) {
                const float enorm = 2.f / (hi_safe(hz, m) - hz[m]);
                for (int b = 0; b < nbins_; ++b) filterbank_[m][b] *= enorm;
            }
        }
    }
    static float hi_safe(const std::vector<float>& hz, int m) {
        const float d = hz[m + 2] - hz[m];
        return hz[m] + (d > 0.f ? d : 1.f);
    }

    MelConfig cfg_;
    int nbins_ = 0;
    std::vector<float> window_;
    std::vector<std::vector<float>> filterbank_;  // n_mels x nbins
};

}  // namespace zm::audio
