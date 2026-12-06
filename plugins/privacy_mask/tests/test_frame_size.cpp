#include "dynamic_mask.hpp"
#include "frame_size.hpp"

#include <gtest/gtest.h>

using namespace zm::privacy;

TEST(PrivacyFrameSizeTest, AnnouncedSizeThatFitsWins) {
    SizeBook book;
    book.announce(1, {640, 360});
    const Size s = book.resolve(1, 3, 640 * 360 * 3, {3840, 2160});   // config names the main stream
    EXPECT_EQ(s.w, 640);
    EXPECT_EQ(s.h, 360);
}

TEST(PrivacyFrameSizeTest, PicksTheAnnouncementThatMatchesTheBytes) {
    SizeBook book;
    book.announce(0, {3840, 2160});
    book.announce(0, {1280, 720});     // a second decode node scales the same stream
    EXPECT_EQ(book.resolve(0, 3, 3840 * 2160 * 3, {}).w, 3840);
    EXPECT_EQ(book.resolve(0, 3, 1280 * 720 * 3, {}).w, 1280);
    EXPECT_EQ(book.resolve(0, 1, 1280 * 720, {}).w, 1280);
}

TEST(PrivacyFrameSizeTest, ConfiguredSizeIsTheFallback) {
    SizeBook book;
    EXPECT_EQ(book.resolve(0, 3, 1280 * 720 * 3, {1280, 720}).w, 1280);
    book.announce(1, {640, 360});      // another stream's announcement does not apply
    EXPECT_EQ(book.resolve(0, 3, 1280 * 720 * 3, {1280, 720}).h, 720);
}

TEST(PrivacyFrameSizeTest, NothingFitsMeansUnknown) {
    SizeBook book;
    book.announce(0, {1920, 1080});
    EXPECT_FALSE(book.resolve(0, 3, 640 * 360 * 3, {}).valid());
    EXPECT_FALSE(book.resolve(0, 3, 640 * 360 * 3, {3840, 2160}).valid());   // too few bytes for the config
    EXPECT_FALSE(SizeBook().resolve(0, 3, 100, {}).valid());
}

TEST(PrivacyFrameSizeTest, PercentRegionsScaleToTheFrame) {
    const std::vector<Pt> poly = {{0, 0}, {50, 0}, {50, 100}, {0, 100}};
    const auto main = percent_to_pixels(poly, {3840, 2160});
    const auto sub = percent_to_pixels(poly, {640, 360});
    EXPECT_FLOAT_EQ(main[1].x, 1920);
    EXPECT_FLOAT_EQ(main[2].y, 2160);
    EXPECT_FLOAT_EQ(sub[1].x, 320);
    EXPECT_FLOAT_EQ(sub[2].y, 360);
}

TEST(PrivacyFrameSizeTest, BoxesFollowTheFrameTheyWereFoundIn) {
    const Box found{320, 180, 64, 36, 640, 360};          // detector ran on the sub stream
    const Box onMain = fit_to_frame(found, 3840, 2160);
    EXPECT_FLOAT_EQ(onMain.x, 1920);
    EXPECT_FLOAT_EQ(onMain.y, 1080);
    EXPECT_FLOAT_EQ(onMain.w, 384);
    EXPECT_FLOAT_EQ(onMain.h, 216);
    const Box unknown{10, 20, 30, 40};                     // an older event with no frame size
    EXPECT_FLOAT_EQ(fit_to_frame(unknown, 3840, 2160).x, 10);
}
