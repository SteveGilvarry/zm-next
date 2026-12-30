// test_redact_check.cpp - bad copies must not pass, and a model must be read as it is meant.
#include "../check_copy.hpp"
#include "../model_classes.hpp"

#include <gtest/gtest.h>

#include <functional>
#include <sstream>

using namespace zm::redact;

namespace {
constexpr int kW = 320, kH = 240;

// A picture as a decoder gives it: textured, and as dark or colourful as asked.
struct Image {
    std::vector<uint8_t> y, u, v;
    explicit Image(int base = 90, int texture = 40) : y(kW * kH), u(kW * kH / 4), v(kW * kH / 4) {
        for (int i = 0; i < kW * kH; ++i) y[i] = static_cast<uint8_t>(base + (i % kW * 7 + i / kW * 13) % (texture + 1));
        for (int i = 0; i < kW * kH / 4; ++i) {
            u[i] = static_cast<uint8_t>(110 + i % 9);
            v[i] = static_cast<uint8_t>(150 + i % 7);
        }
    }
    void black(int x0, int y0, int x1, int y1, bool luma = true, bool colour = true) {
        for (int py = y0; py < y1; ++py)
            for (int px = x0; px < x1; ++px) {
                if (luma) y[py * kW + px] = 0;
                if (colour) u[py / 2 * (kW / 2) + px / 2] = v[py / 2 * (kW / 2) + px / 2] = 128;
            }
    }
    void pixelate(int x0, int y0, int x1, int y1, int block) {
        zm::privacy::pixelate_rect(y.data(), kW, kH, 1, {x0, y0, x1, y1}, block);
        for (auto* c : {&u, &v}) zm::privacy::pixelate_rect(c->data(), kW / 2, kH / 2, 1, {x0 / 2, y0 / 2, x1 / 2, y1 / 2}, block / 2);
    }
    Picture at(int64_t pts) const {
        Picture p;
        p.pts_usec = pts;
        p.width = kW;
        p.height = kH;
        p.yuv420 = true;
        p.plane[0] = y.data();
        p.plane[1] = u.data();
        p.plane[2] = v.data();
        p.stride[0] = kW;
        p.stride[1] = p.stride[2] = kW / 2;
        return p;
    }
};

Scan scan_of(std::vector<int64_t> times) {
    Scan s;
    s.width = kW;
    s.height = kH;
    s.checked.assign(times.size(), true);
    s.times = std::move(times);
    return s;
}
const Box kBox{40, 40, 80, 120};

// What the check says about one picture with `boxes` covered.
std::string verdict(const Image& image, const std::vector<Box>& boxes, int block = 0, bool all = false,
                    const std::vector<std::vector<zm::privacy::Pt>>& zones = {}) {
    const Scan scan = scan_of({0});
    const std::vector<Cover> plan{{all, boxes}};
    CopyCheck check(scan, plan, {0}, zones, block);
    try {
        check.look(image.at(0));
        check.finish();
    } catch (const std::runtime_error& e) { return e.what(); }
    return "";
}
const std::string kShows = "the copy shows something that should be covered, at 0.000000 seconds";
}  // namespace

TEST(CheckCopy, SolidCoverMustBeBlackAndGrey) {
    // Bright, dark, and at night: what was there must not matter.
    for (const Image& picture : {Image(90, 40), Image(30, 12), Image(22, 3)}) {
        Image good = picture;
        good.black(40, 40, 120, 160);
        EXPECT_EQ(verdict(good, {kBox}), "");
        EXPECT_EQ(verdict(picture, {kBox}), kShows) << "not covered at all";
        Image colour = picture;
        colour.black(40, 40, 120, 160, true, false);
        EXPECT_EQ(verdict(colour, {kBox}), kShows) << "the colours show";
        Image luma = picture;
        luma.black(40, 40, 120, 160, false, true);
        EXPECT_EQ(verdict(luma, {kBox}), kShows);
        Image late = picture;
        late.black(60, 40, 140, 160);
        EXPECT_EQ(verdict(late, {kBox}), kShows) << "where they were a moment ago";
        EXPECT_EQ(verdict(good, {}, 0, true), kShows) << "a picture that is to be covered whole";
    }
}

TEST(CheckCopy, FindsAFaceInALargeCover) {
    Image picture;
    picture.black(0, 0, kW, kH);
    EXPECT_EQ(verdict(picture, {}, 0, true), "");
    for (int y = 100; y < 112; ++y)
        for (int x = 200; x < 212; ++x) picture.y[y * kW + x] = 120;   // a five hundredth of it
    EXPECT_EQ(verdict(picture, {}, 0, true), kShows);
}

TEST(CheckCopy, LooksAtSmallBoxesToo) {
    Image picture;
    EXPECT_EQ(verdict(picture, {{100, 100, 10, 10}}), kShows);
    picture.black(100, 100, 110, 110);
    EXPECT_EQ(verdict(picture, {{100, 100, 10, 10}}), "");
}

// The kept person's box cuts a thin strip off the cover, right beside them.
TEST(CheckCopy, AThinStripIsJudgedByItsOwnPixels) {
    for (const int thin : {1, 2, 3, 5}) {
        for (const int x : {100, 101}) {
            Image picture(200, 40);
            const std::vector<Box> strips{{static_cast<float>(x), 50, static_cast<float>(thin), 60}, {150, static_cast<float>(x), 60, static_cast<float>(thin)}};
            EXPECT_EQ(verdict(picture, strips), kShows) << thin;
            // The colour of a pixel at the edge is shared with the one outside.
            for (const auto& b : strips) {
                const int x0 = static_cast<int>(b.x), y0 = static_cast<int>(b.y), x1 = static_cast<int>(b.right()), y1 = static_cast<int>(b.bottom());
                picture.black(x0, y0, x1, y1, true, false);
                picture.black((x0 + 1) & ~1, (y0 + 1) & ~1, x1 & ~1, y1 & ~1);
            }
            EXPECT_EQ(verdict(picture, strips), "") << thin;
        }
    }
}

TEST(CheckCopy, PixelatedCoverMustBeFlatBlocks) {
    for (const int texture : {40, 12}) {
        Image picture(60, texture);
        EXPECT_EQ(verdict(picture, {kBox}, 16), kShows) << "not covered at all";
        Image good = picture;
        good.pixelate(40, 40, 120, 160, 16);
        good.pixelate(100, 100, 200, 200, 16);   // the later one is on top
        EXPECT_EQ(verdict(good, {kBox, {100, 100, 100, 100}}, 16), "");
        Image fine = picture;
        fine.pixelate(40, 40, 120, 160, 1);
        EXPECT_EQ(verdict(fine, {kBox}, 16), kShows) << "blocks of one pixel";
        EXPECT_EQ(verdict(good, {}, 16, true), kShows) << "a picture nobody checked is black, not pixelated";
    }
}

TEST(CheckCopy, ZonesAreBlackWhateverTheStyle) {
    const std::vector<std::vector<zm::privacy::Pt>> zones{{{160, 0}, {320, 0}, {320, 120}, {160, 120}}};
    for (const int block : {0, 16}) {
        Image picture;
        picture.pixelate(160, 0, 320, 120, 16);
        EXPECT_EQ(verdict(picture, {}, block, false, zones), kShows);
        picture.black(160, 0, 320, 120);
        EXPECT_EQ(verdict(picture, {}, block, false, zones), "");
    }
}

// Two pictures a millisecond apart, and one that comes twice. Each has a cover of its own.
TEST(CheckCopy, GoesByTheOrderOfThePictures) {
    const Scan scan = scan_of({5000, 6000, 45000});
    const std::vector<Cover> plan{{false, {kBox}}, {false, {}}, {true, {}}};
    Image covered, open, whole;
    covered.black(40, 40, 120, 160);
    whole.black(0, 0, kW, kH);
    CopyCheck good(scan, plan, {0, 1, 2, 2}, {}, 0);
    good.look(covered.at(0));
    good.look(open.at(1000));
    good.look(whole.at(40000));
    EXPECT_THROW(good.finish(), std::runtime_error) << "one is missing";
    good.look(whole.at(40000));
    EXPECT_NO_THROW(good.finish());
    EXPECT_THROW(good.look(whole.at(80000)), std::runtime_error) << "one too many";
    CopyCheck swapped(scan, plan, {0, 1, 2}, {}, 0);
    EXPECT_THROW(swapped.look(open.at(0)), std::runtime_error);
    CopyCheck late(scan, plan, {0, 1, 2}, {}, 0);
    late.look(covered.at(0));
    EXPECT_THROW(late.look(open.at(39000)), std::runtime_error) << "at another time than it was";
}

namespace {
std::string varint(uint64_t v) {
    std::string s;
    for (; v > 127; v >>= 7) s += static_cast<char>(v & 127 | 128);
    return s + static_cast<char>(v);
}
std::string number(int field, uint64_t v) { return varint(field << 3) + varint(v); }
std::string bytes(int field, const std::string& s) { return varint(field << 3 | 2) + varint(s.size()) + s; }
std::string output(std::vector<int> shape) {
    std::string dims;
    for (const int d : shape) dims += bytes(1, d < 0 ? bytes(2, "N") : number(1, d));
    return bytes(12, bytes(1, "output") + bytes(2, bytes(1, number(1, 1) + bytes(2, dims))));
}
ModelClasses read(const std::string& model) {
    std::istringstream in(model);
    return model_classes(in);
}
}  // namespace

TEST(ModelClasses, ReadsTheNamesAndTheShapes) {
    const std::string graph = bytes(7, bytes(5, std::string(5000, 'w')) + output({1, 8400, 85}) + output({-1, 300}));
    const auto m = read(number(1, 8) + graph + bytes(14, bytes(1, "names") + bytes(2, "{1: \"driver's seat\", 0: 'Person', 10: 'car'}")));
    EXPECT_EQ(m.names, (std::vector<std::string>{"person", "driver's seat", "car"}));
    EXPECT_EQ(m.outputs, (std::vector<std::vector<int64_t>>{{1, 8400, 85}, {-1, 300}}));
    const auto detr = read(bytes(14, bytes(1, "rfdetr_inference") + bytes(2, R"({"class_id_to_name":{"3":"car","1":"person"}})")));
    EXPECT_EQ(detr.names, (std::vector<std::string>{"person", "car"}));
}

TEST(ModelClasses, AFileThatIsNoModelHasNone) {
    for (const std::string text : {"", "not a model", "\x3a\xff\xff\xff\xff\x7f", "\x72"}) {
        const auto m = read(text);
        EXPECT_TRUE(m.names.empty());
        EXPECT_TRUE(m.outputs.empty());
    }
}
