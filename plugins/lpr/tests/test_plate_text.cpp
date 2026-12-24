// Plate formats, normalising and the watchlist.
#include "../plate_text.hpp"

#include <gtest/gtest.h>

using namespace zm::lpr;
using Strings = std::vector<std::string>;

TEST(PlateText, NormalizesSpacesDashesAndCase) {
    EXPECT_EQ(normalize_plate("abc-12 3"), "ABC123");
    EXPECT_EQ(normalize_plate("-"), "");
}

TEST(PlateText, FitsPattern) {
    EXPECT_TRUE(fits("1AB2CD", "9AA9AA"));
    EXPECT_FALSE(fits("ABC123", "9AA9AA"));
    EXPECT_FALSE(fits("1AB2C", "9AA9AA"));
}

TEST(PlateText, ExpandsNamedSet) {
    std::string error;
    EXPECT_EQ(expand_formats({"au-vic", "99AAA"}, error),
              (Strings{"9AA9AA", "AAA999", "AAA99A", "AAA9AA", "99AAA"}));
    EXPECT_EQ(error, "");
}

TEST(PlateText, NoFormatsIsFine) {
    std::string error;
    EXPECT_TRUE(expand_formats({}, error).empty());
    EXPECT_EQ(error, "");
}

TEST(PlateText, RejectsUnknownFormat) {
    for (const std::string bad : {"au-vix", "9A-9", ""}) {
        std::string error;
        EXPECT_TRUE(expand_formats({"AAA999", bad}, error).empty()) << bad;
        EXPECT_NE(error.find("\"" + bad + "\""), std::string::npos) << error;
    }
}

TEST(PlateText, RejectsTooLong) {
    std::string error;
    EXPECT_TRUE(expand_formats({"AAAAAAAAAA9"}, error).empty());
    EXPECT_NE(error, "");
}

TEST(PlateText, WatchlistIgnoresSpacing) {
    EXPECT_TRUE(watchlisted({"abc 123"}, "ABC123"));
    EXPECT_FALSE(watchlisted({"abc 123"}, "ABC124"));
    EXPECT_FALSE(watchlisted({"-"}, ""));   // an entry with no letters matches nothing
}
