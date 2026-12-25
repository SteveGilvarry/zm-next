#pragma once

// Combines every read of one plate, over a whole visit, into one result.
//
// Each read is a probability for every character at every position. Adding up
// their logarithms lets many poor views settle a character that no single view
// shows clearly. The cut-offs come from the measurements in
// docs/superpowers/specs/2026-12-25-lpr-design.md.
//
// Larger views count for more, but a plate is only certain when every character
// was also seen by itself in kAgreeing views.

#include "plate_text.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace zm::lpr {

enum class Verdict { Unreadable, Doubtful, Confident };

struct PlateResult {
    Verdict verdict = Verdict::Unreadable;
    std::string text;         // empty when Unreadable
    float confidence = 0;     // of the least certain character, 0-1
    int views = 0;
};

class PlateVote {
public:
    static constexpr int kSlots = static_cast<int>(kMaxPlateLength);
    static constexpr int kPad = 36;               // classes: 0-9, A-Z, padding
    static constexpr int kClasses = kPad + 1;

    // `probs` is slots*classes probabilities, `plate_px` the plate's width in the
    // frame. A read that starts with padding means "this is not a plate":
    // false, and it doesn't count.
    bool add(const float* probs, int slots, int classes, float plate_px) {
        if (!probs || slots != kSlots || classes != kClasses || !(plate_px > 0)) return false;
        if (std::max_element(probs, probs + kClasses) - probs == kPad) return false;
        const double weight = (plate_px / 45.0) * (plate_px / 45.0);
        for (int i = 0; i < kSlots * kClasses; ++i)
            sum_[i] += weight * std::log(std::clamp(static_cast<double>(probs[i]), 1e-3, 1.0));
        weight_ += weight;
        widest_ = std::max(widest_, plate_px);
        ++views_;
        std::array<Seen, kSlots> seen;
        for (int k = 0; k < kSlots; ++k) {
            const float* p = probs + k * kClasses;
            seen[k] = {static_cast<uint8_t>(std::max_element(p, p + 10) - p),
                       static_cast<uint8_t>(std::max_element(p + 10, p + kPad) - p),
                       static_cast<uint8_t>(std::max_element(p, p + kClasses) - p)};
        }
        seen_.push_back(seen);
        return true;
    }

    int views() const { return views_; }

    PlateResult result(const std::vector<std::string>& patterns) const {
        PlateResult r;
        r.views = views_;
        if (views_ < kMinViews) return r;

        const Read free = free_read();
        Read best = free;
        bool allowed = true;
        if (!patterns.empty()) {
            best = Read{};
            for (const auto& p : patterns) {
                const Read f = pattern_read(p);
                if (f.score > best.score) best = f;
            }
            // Clearly something else: a custom plate, or a layout not listed.
            if (free.text != best.text && free.score - best.score > kFreeAdvantage) {
                best = free;
                allowed = false;
            }
        }
        // One character in dispute still leaves a plate worth looking for, if the rest
        // was close enough to read well and fits a layout. Two don't.
        const bool one_disputed = allowed && widest_ >= kNearPx && best.next_margin >= kDoubtfulMargin;
        if (best.score < kMinScore || (best.margin < kDoubtfulMargin && !one_disputed)) return r;
        const bool sure = allowed && best.margin >= kConfidentMargin && agreeing(best.text, !patterns.empty()) >= kAgreeing;
        r.verdict = sure ? Verdict::Confident : Verdict::Doubtful;
        r.text = best.text;
        r.confidence = static_cast<float>(1 / (1 + std::exp(-best.margin)));
        return r;
    }

private:
    static constexpr int kMinViews = 3, kAgreeing = 5;
    static constexpr int kMinFreeLength = 3;
    static constexpr float kNearPx = 50;
    static constexpr double kMinScore = -12, kDoubtfulMargin = .5, kConfidentMargin = 1.6, kFreeAdvantage = 1;

    struct Read {
        double score = -std::numeric_limits<double>::infinity();
        double margin = std::numeric_limits<double>::infinity();        // smallest gap to the runner-up
        double next_margin = std::numeric_limits<double>::infinity();   // and the smallest of the other characters
        std::string text;

        void lead(double by) {
            next_margin = std::min(next_margin, std::max(margin, by));
            margin = std::min(margin, by);
        }
    };

    struct Seen { uint8_t digit, letter, any; };   // likeliest classes at one position in one view

    // How many views show the least seen character of `text`. With a known layout
    // a view only has to pick the right digit or letter, not tell O from 0.
    int agreeing(const std::string& text, bool layout) const {
        int least = views_;
        for (int k = 0; k < std::min(static_cast<int>(text.size()) + 1, kSlots); ++k) {
            const bool end = k == static_cast<int>(text.size());
            const bool digit = !end && text[k] <= '9';
            const int want = end ? kPad : digit ? text[k] - '0' : text[k] - 'A' + 10;
            least = std::min(least, static_cast<int>(std::count_if(seen_.begin(), seen_.end(), [&](const auto& view) {
                const Seen& s = view[k];
                return want == (!layout || end ? s.any : digit ? s.digit : s.letter);
            })));
        }
        return least;
    }

    double at(int slot, int cls) const { return sum_[slot * kClasses + cls] / weight_; }
    static char character(int cls) { return static_cast<char>(cls < 10 ? '0' + cls : 'A' + cls - 10); }

    // Best class in [from, to), and how far it leads the others there.
    int best_class(int slot, int from, int to, double& lead) const {
        int best = from;
        double second = -std::numeric_limits<double>::infinity();
        for (int c = from + 1; c < to; ++c) {
            if (at(slot, c) > at(slot, best)) {
                second = at(slot, best);
                best = c;
            } else {
                second = std::max(second, at(slot, c));
            }
        }
        lead = at(slot, best) - second;
        return best;
    }

    double padding_from(int slot) const {
        double s = 0;
        for (; slot < kSlots; ++slot) s += at(slot, kPad);
        return s;
    }

    Read pattern_read(const std::string& pattern) const {
        Read r;
        const int n = static_cast<int>(pattern.size());
        r.score = padding_from(n);
        for (int k = 0; k < n; ++k) {
            double lead;
            const bool digit = pattern[k] == '9';
            const int c = best_class(k, digit ? 0 : 10, digit ? 10 : kPad, lead);
            r.score += at(k, c);
            r.lead(lead);
            r.text.push_back(character(c));
        }
        return r;
    }

    // The best length with any characters. Where the plate ends counts too, so an
    // unsure last character is not hidden.
    Read free_read() const {
        Read r;
        std::array<int, kSlots> chars{};
        std::array<double, kSlots> chars_score{};
        for (int k = 0; k < kSlots; ++k) {
            double lead;
            chars[k] = best_class(k, 0, kPad, lead);
            chars_score[k] = at(k, chars[k]);
        }
        int length = 0;
        for (int n = kMinFreeLength; n <= kSlots; ++n) {
            double s = padding_from(n);
            for (int k = 0; k < n; ++k) s += chars_score[k];
            if (s > r.score) {
                r.score = s;
                length = n;
            }
        }
        for (int k = 0; k < std::min(length + 1, kSlots); ++k) {
            const int want = k < length ? chars[k] : kPad;
            double other = -std::numeric_limits<double>::infinity();
            for (int c = 0; c < kClasses; ++c)
                if (c != want) other = std::max(other, at(k, c));
            r.lead(at(k, want) - other);
            if (k < length) r.text.push_back(character(chars[k]));
        }
        return r;
    }

    std::array<double, kSlots * kClasses> sum_{};
    double weight_ = 0;
    float widest_ = 0;
    int views_ = 0;
    std::vector<std::array<Seen, kSlots>> seen_;   // one per view
};

}  // namespace zm::lpr
