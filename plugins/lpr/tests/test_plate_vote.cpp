// Combining reads of one plate. Probabilities are laid out as the reader gives
// them: 10 positions of 37 classes, 0-9 A-Z then padding.
#include "../plate_vote.hpp"
#include "../plate_text.hpp"

#include <gtest/gtest.h>

#include <map>

using namespace zm::lpr;

namespace {
constexpr int kSlots = 10, kClasses = 37;

int cls(char c) { return c == '_' ? 36 : is_digit(c) ? c - '0' : 10 + c - 'A'; }

// `text` read with probability p per character, the rest spread evenly.
// `alt` puts a second character's probability at one position.
std::vector<float> read(const std::string& text, float p, int alt_slot = -1, char alt = '_', float alt_p = 0) {
    std::vector<float> out(kSlots * kClasses);
    for (int k = 0; k < kSlots; ++k) {
        const bool has_alt = k == alt_slot;
        const float rest = (1 - p - (has_alt ? alt_p : 0)) / (kClasses - (has_alt ? 2 : 1));
        for (int c = 0; c < kClasses; ++c) out[k * kClasses + c] = rest;
        out[k * kClasses + cls(k < static_cast<int>(text.size()) ? text[k] : '_')] = p;
        if (has_alt) out[k * kClasses + cls(alt)] = alt_p;
    }
    return out;
}

void add(PlateVote& v, const std::vector<float>& probs, float px, int times = 1) {
    for (int i = 0; i < times; ++i) v.add(probs.data(), kSlots, kClasses, px);
}

std::vector<std::string> vic() {
    std::string error;
    return expand_formats({"au-vic"}, error);
}
}  // namespace

TEST(PlateVote, FiveClearReadsAreConfident) {
    PlateVote v;
    add(v, read("ABC123", .95f), 60, 5);
    for (const auto& patterns : {std::vector<std::string>{}, vic()}) {
        const auto r = v.result(patterns);
        EXPECT_EQ(r.verdict, Verdict::Confident);
        EXPECT_EQ(r.text, "ABC123");
        EXPECT_EQ(r.views, 5);
        EXPECT_GT(r.confidence, .8f);
    }
}

TEST(PlateVote, FewClearReadsAreDoubtful) {
    PlateVote v;
    add(v, read("ABC123", .95f), 60, 4);
    for (const auto& patterns : {std::vector<std::string>{}, vic()}) {
        EXPECT_EQ(v.result(patterns).verdict, Verdict::Doubtful);
        EXPECT_EQ(v.result(patterns).text, "ABC123");
    }
}

// However big and clear, one view never decides against the others.
TEST(PlateVote, OneBigViewIsNotCertain) {
    PlateVote v;
    add(v, read("ABC123", .95f), 250);
    add(v, read("ABC128", .95f), 40, 8);
    EXPECT_EQ(v.result({}).text, "ABC123");
    EXPECT_EQ(v.result({}).verdict, Verdict::Doubtful);
    EXPECT_EQ(v.result(vic()).verdict, Verdict::Doubtful);
}

// Every view gets one character wrong, each time another one.
TEST(PlateVote, CharactersMayComeFromDifferentViews) {
    PlateVote v;
    for (int i = 0; i < 12; ++i) add(v, read("ABC123", .7f, i % 6, i % 6 < 3 ? 'X' : '7', .2f), 60);
    std::string text = "ABC123";
    for (int i = 0; i < 6; ++i) {
        std::string wrong = text;
        wrong[i] = i < 3 ? 'X' : '7';
        add(v, read(wrong, .6f), 60);
    }
    EXPECT_EQ(v.result({}).verdict, Verdict::Confident);
    EXPECT_EQ(v.result({}).text, "ABC123");
}

TEST(PlateVote, TwoReadsAreNotEnough) {
    PlateVote v;
    add(v, read("ABC123", .95f), 60, 2);
    EXPECT_EQ(v.result({}).verdict, Verdict::Unreadable);
    EXPECT_EQ(v.result({}).text, "");
}

TEST(PlateVote, EmptyReadsAreIgnored) {
    PlateVote v;
    add(v, read("", .99f), 60, 10);
    EXPECT_EQ(v.result({}).views, 0);
    EXPECT_EQ(v.result({}).verdict, Verdict::Unreadable);
}

TEST(PlateVote, BadShapesAreIgnored) {
    PlateVote v;
    v.add(nullptr, kSlots, kClasses, 60);
    v.add(read("ABC123", .95f).data(), kSlots, 36, 60);
    add(v, read("ABC123", .95f), 0);
    EXPECT_EQ(v.result({}).views, 0);
}

TEST(PlateVote, MajorityBeatsOneWrongRead) {
    PlateVote v;
    add(v, read("ABC123", .9f), 60, 4);
    add(v, read("ABC128", .9f), 60);
    EXPECT_EQ(v.result({}).text, "ABC123");
}

TEST(PlateVote, LargePlateOutweighsSmall) {
    PlateVote v;
    add(v, read("ABC123", .9f), 120);
    add(v, read("ABC128", .9f), 40, 2);
    EXPECT_EQ(v.result({}).text, "ABC123");
}

TEST(PlateVote, FormatSettlesLookalike) {
    PlateVote v;
    add(v, read("IAB2CD", .5f, 0, '1', .45f), 60, 3);
    EXPECT_EQ(v.result({"9AA9AA"}).text, "1AB2CD");
    EXPECT_EQ(v.result({}).verdict, Verdict::Doubtful);   // nothing to settle it
}

// On Victorian plates 1 and I look alike, and so do 0 and O.
TEST(PlateVote, VictorianPlateStartsWithADigit) {
    PlateVote v;
    auto seen = read("IBC40Z", .5f, 0, '1', .4f);
    seen[4 * kClasses + cls('O')] = .4f;
    add(v, seen, 60, 8);
    EXPECT_EQ(v.result(vic()).text, "1BC4OZ");
}

TEST(PlateVote, CustomPlateIsDoubtful) {
    PlateVote v;
    add(v, read("QZX00", .95f), 60, 5);
    EXPECT_EQ(v.result(vic()).verdict, Verdict::Doubtful);
    EXPECT_EQ(v.result(vic()).text, "QZX00");
}

TEST(PlateVote, CustomPlateWithoutFormatsIsConfident) {
    PlateVote v;
    add(v, read("QZX00", .95f), 60, 5);
    EXPECT_EQ(v.result({}).verdict, Verdict::Confident);
}

TEST(PlateVote, EvenSplitIsNotConfident) {
    PlateVote v;
    add(v, read("ABC123", .9f), 60, 3);
    add(v, read("ABC128", .9f), 60, 3);
    EXPECT_NE(v.result({}).verdict, Verdict::Confident);
}

// A big plate must not turn a shaky read into a sure one.
TEST(PlateVote, LargePlateDoesNotHideDoubt) {
    PlateVote v;
    add(v, read("ABC123", .5f, 5, '8', .3f), 200, 5);
    EXPECT_NE(v.result({}).verdict, Verdict::Confident);
    EXPECT_NE(v.result(vic()).verdict, Verdict::Confident);
}

// Is there a sixth character or not?
TEST(PlateVote, UnsureLengthIsNotConfident) {
    PlateVote v;
    add(v, read("ABC12", .5f, 5, '3', .45f), 60, 5);
    EXPECT_NE(v.result({}).verdict, Verdict::Confident);
}

// M or W: the rest of the plate is worth keeping.
TEST(PlateVote, OneDisputedCharacterIsDoubtful) {
    for (const auto& patterns : {std::vector<std::string>{}, vic()}) {
        PlateVote v;
        add(v, read("ABM123", .95f), 60, 3);
        add(v, read("ABW123", .95f), 60, 3);
        const auto r = v.result(patterns);
        EXPECT_EQ(r.verdict, Verdict::Doubtful);
        EXPECT_TRUE(r.text == "ABM123" || r.text == "ABW123") << r.text;
        EXPECT_LT(r.confidence, .63f);
    }
}

TEST(PlateVote, TwoDisputedCharactersAreUnreadable) {
    for (const auto& patterns : {std::vector<std::string>{}, vic()}) {
        PlateVote v;
        add(v, read("ABM128", .95f), 60, 3);
        add(v, read("ABW123", .95f), 60, 3);
        EXPECT_EQ(v.result(patterns).verdict, Verdict::Unreadable);
        EXPECT_EQ(v.result(patterns).text, "");
    }
}

// Far away, one character in dispute mostly means the others are wrong too.
TEST(PlateVote, DisputedCharacterOnASmallPlateIsUnreadable) {
    PlateVote v;
    add(v, read("ABM123", .95f), 40, 3);
    add(v, read("ABW123", .95f), 40, 3);
    EXPECT_EQ(v.result(vic()).verdict, Verdict::Unreadable);
}

TEST(PlateVote, DisputedCharacterNeedsAKnownLayout) {
    PlateVote v;
    add(v, read("MYCAM", .95f), 60, 3);
    add(v, read("MYCAW", .95f), 60, 3);
    EXPECT_EQ(v.result(vic()).verdict, Verdict::Unreadable);
    EXPECT_EQ(v.result({}).verdict, Verdict::Doubtful);   // any layout will do
}
