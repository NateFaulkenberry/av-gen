// ADR-3209: how much of the picture changes, on made-up pictures.

#include "api/picture_change.hpp"

#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <vector>

using namespace avgen;
using Catch::Approx;

namespace {

struct Picture {
    std::size_t w = 0;
    std::size_t h = 0;
    std::vector<std::uint8_t> px;
    Picture(std::size_t width, std::size_t height, std::uint8_t grey) : w(width), h(height), px(width * height * 4, grey) {}
    // A square of `grey`, in fractions of the picture's width.
    Picture& square(double x, double y, double size, std::uint8_t grey) {
        const auto s = static_cast<std::size_t>(size * static_cast<double>(w));
        const auto x0 = static_cast<std::size_t>(x * static_cast<double>(w));
        const auto y0 = static_cast<std::size_t>(y * static_cast<double>(w));
        for (std::size_t j = y0; j < std::min(h, y0 + s); ++j) {
            for (std::size_t i = x0; i < std::min(w, x0 + s); ++i) {
                for (std::size_t c = 0; c < 3; ++c) px[(j * w + i) * 4 + c] = grey;
            }
        }
        return *this;
    }
};

} // namespace

TEST_CASE("picture change: one frame's share is the area that changed, at every size", "[api][picture-change]") {
    // 640x360 is 32x18 blocks of 20: a square of 8 blocks a side is 64 of 576, 11.1%. The same picture larger is the same.
    for (const std::size_t scale : {1u, 3u, 6u}) {
        api::PictureChangeMeter m(30.0);
        const Picture dark(640 * scale, 360 * scale, 20);
        const Picture lit = Picture(dark).square(0.25, 0.125, 0.25, 200);
        for (const Picture* p : {&dark, &dark, &lit, &lit}) m.add(p->px, p->w, p->h);
        REQUIRE(m.result().oneFrame.size() == 3);
        CHECK(m.result().oneFrame[0] == 0.0f);
        CHECK(m.result().oneFrame[1] == Approx(100.0 * 64.0 / 576.0));
        CHECK(m.result().oneFrame[2] == 0.0f);
        const auto j = api::pictureChangeJson(m.result(), 40.0, 30.0);
        REQUIRE(j.at("oneFrame").at("largest").size() == 1);
        CHECK(j.at("oneFrame").at("largest")[0].at("time") == 40.067);
        CHECK(j.at("oneFrame").at("max") == 11.1);
    }
}

TEST_CASE("picture change: a small thing that moves is movement and not a jump; a pulsing light is neither",
          "[api][picture-change]") {
    api::PictureChangeMeter dots(10.0);
    api::PictureChangeMeter light(10.0);
    for (int i = 0; i < 40; ++i) {
        const Picture p = Picture(640, 360, 20).square(0.1 + 0.02 * i, 0.2, 0.012, 250).square(0.9 - 0.02 * i, 0.4, 0.012, 250);
        dots.add(p.px, p.w, p.h);
        const Picture q(640, 360, static_cast<std::uint8_t>(40 + 12 * (i / 2 % 2)));
        light.add(q.px, q.w, q.h);
    }
    REQUIRE(dots.result().moving.size() == 19);
    CHECK(dots.result().moving[5] > 0.02f);
    for (const float v : light.result().moving) CHECK(v == 0.0f);
    for (const float v : light.result().oneFrame) CHECK(v == 0.0f); // 12 of 255 is under the block's step
}

TEST_CASE("picture change: passages are ranked by movement, over the song's clock", "[api][picture-change]") {
    api::PictureChange c;
    c.sampleFrames = 2;
    c.oneFrame.assign(339, 0.0f); // 34 s at 10 fps: 10, 10 and a last 14 (4 s is under half a passage)
    for (std::size_t i = 0; i < 169; ++i) {
        const double t = static_cast<double>((i + 1) * 2) / 10.0;
        c.moving.push_back(t < 10.0 ? 5.0f : t < 20.0 ? 30.0f : 12.0f);
    }
    const auto j = api::pictureChangeJson(c, 100.0, 10.0);
    CHECK(j.at("passageSeconds") == 10.0);
    REQUIRE(j.at("passages").size() == 3);
    CHECK(j.at("passages")[0] == nlohmann::json{{"start", 110.0}, {"end", 120.0}, {"moving", 30.0}});
    CHECK(j.at("passages")[1] == nlohmann::json{{"start", 120.0}, {"end", 134.0}, {"moving", 12.0}});
    CHECK(j.at("passages")[2].at("start") == 100.0);
    CHECK(api::pictureChangeLine(j) ==
          "one frame changes at most 0.0% of the picture; most moves at 110-120 s (30.0%), then 120-134 s (12.0%)");
    // An hour has at most 40.
    c.oneFrame.assign(35999, 0.0f);
    c.moving.assign(17999, 1.0f);
    const auto hour = api::pictureChangeJson(c, 0.0, 10.0);
    CHECK(hour.at("passageSeconds") == 90.0);
    CHECK(hour.at("passages").size() == 40);
}

TEST_CASE("picture change: one frame, or none, is null; a frame of another size starts over", "[api][picture-change]") {
    api::PictureChangeMeter m(30.0);
    CHECK(api::pictureChangeJson(m.result(), 0.0, 30.0).is_null());
    const Picture a(64, 36, 10);
    m.add(a.px, a.w, a.h);
    CHECK(api::pictureChangeJson(m.result(), 0.0, 30.0).is_null());
    CHECK(api::pictureChangeLine(nullptr).empty());
    const Picture tiny(3, 2, 200); // smaller than the grid
    m.add(tiny.px, tiny.w, tiny.h);
    CHECK(m.result().oneFrame.empty());
    m.add(Picture(3, 2, 10).px, 3, 2);
    REQUIRE(m.result().oneFrame.size() == 1);
    CHECK(m.result().oneFrame[0] == 100.0f);
    m.add(std::vector<std::uint8_t>(4), 3, 2); // too few bytes for its size: left out
    CHECK(m.result().oneFrame.size() == 1);
}

TEST_CASE("picture change: the cost of one frame", "[.][picture-change-cost]") {
    const Picture hd(1920, 1080, 90);
    const Picture uhd(3840, 2160, 90);
    api::PictureChangeMeter a(30.0);
    api::PictureChangeMeter b(30.0);
    BENCHMARK("1920x1080") { a.add(hd.px, hd.w, hd.h); return a.result().oneFrame.size(); };
    BENCHMARK("3840x2160") { b.add(uhd.px, uhd.w, uhd.h); return b.result().oneFrame.size(); };
}
