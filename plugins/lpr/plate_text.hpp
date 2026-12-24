#pragma once

// Plate text: normalising, allowed layouts ("formats") and the watchlist.
//
// A format is a pattern such as 9AA9AA, where 9 is a digit and A a letter, or
// the name of a set of patterns.

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace zm::lpr {

constexpr std::size_t kMaxPlateLength = 10;   // the reader's character positions

// ASCII only, whatever the locale: plates the reader can produce are 0-9 A-Z.
inline bool is_digit(char c) { return c >= '0' && c <= '9'; }
inline bool is_letter(char c) { return c >= 'A' && c <= 'Z'; }

// Uppercase, letters and digits only.
inline std::string normalize_plate(const std::string& in) {
    std::string out;
    for (char c : in) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        if (is_digit(c) || is_letter(c)) out.push_back(c);
    }
    return out;
}

inline bool fits(const std::string& plate, const std::string& pattern) {
    return plate.size() == pattern.size() &&
           std::equal(plate.begin(), plate.end(), pattern.begin(),
                      [](char c, char p) { return p == '9' ? is_digit(c) : is_letter(c); });
}

// Expand named sets and check patterns. On a bad entry: empty result and `error` set.
inline std::vector<std::string> expand_formats(const std::vector<std::string>& in, std::string& error) {
    static const std::vector<std::pair<std::string, std::vector<std::string>>> kSets = {
        {"au-vic", {"9AA9AA", "AAA999", "AAA99A", "AAA9AA"}},
    };
    error.clear();
    std::vector<std::string> out;
    for (const auto& f : in) {
        const auto set = std::find_if(kSets.begin(), kSets.end(), [&](const auto& s) { return s.first == f; });
        if (set != kSets.end()) {
            out.insert(out.end(), set->second.begin(), set->second.end());
            continue;
        }
        const bool pattern = !f.empty() && f.size() <= kMaxPlateLength &&
                             std::all_of(f.begin(), f.end(), [](char c) { return c == '9' || c == 'A'; });
        if (!pattern) {
            error = "format \"" + f + "\" is neither a known set (au-vic) nor a pattern of up to " +
                    std::to_string(kMaxPlateLength) + " characters, 9 for a digit and A for a letter";
            return {};
        }
        out.push_back(f);
    }
    return out;
}

inline bool watchlisted(const std::vector<std::string>& list, const std::string& plate) {
    return !plate.empty() && std::any_of(list.begin(), list.end(),
                                         [&](const std::string& w) { return normalize_plate(w) == plate; });
}

}  // namespace zm::lpr
