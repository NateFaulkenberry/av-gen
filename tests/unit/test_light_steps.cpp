// ADR-3206: the brightness steps of a render, on made-up pictures.

#include "api/light_steps.hpp"

#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <vector>

using namespace avgen;
using Catch::Approx;

namespace {

std::vector<std::uint8_t> picture(std::size_t pixels, std::array<std::uint8_t, 3> c) {
    std::vector<std::uint8_t> out;
    for (std::size_t i = 0; i < pixels; ++i) out.insert(out.end(), {c[0], c[1], c[2], 255});
    return out;
}

} // namespace

TEST_CASE("light steps: a picture's brightness is every pixel's, on the 0-255 scale", "[api][light-steps]") {
    CHECK(api::meanBrightness(picture(100, {255, 255, 255})) == Approx(255.0));
    CHECK(api::meanBrightness(picture(100, {0, 0, 0})) == 0.0);
    CHECK(api::meanBrightness(picture(100, {0, 255, 0})) == Approx(0.7152 * 255.0)); // weighted, not the brightest channel
    // One bright pixel in many counts for its share, wherever it is; past one summing block too.
    auto p = picture(200000, {10, 10, 10});
    p[4 * 199999] = p[4 * 199999 + 1] = p[4 * 199999 + 2] = 210;
    CHECK(api::meanBrightness(p) == Approx(10.0 + 200.0 / 200000.0));
    CHECK(api::meanBrightness(picture(8294400, {255, 255, 255})) == Approx(255.0)); // 4K white: the sums do not overflow
    CHECK(api::meanBrightness({}) == 0.0);
}

TEST_CASE("light steps: a known sequence gives its steps, with the time each arrives", "[api][light-steps]") {
    // 10 fps from 30 s: steps 1, 1, 20 (up, at 30.3), 6 (down, at 30.4), 0, 5 (at 30.6).
    const std::vector<double> b{10, 11, 12, 32, 26, 26, 31};
    const auto s = api::lightStepsJson(b, 30.0, 10.0);
    CHECK(s.at("max") == 20.0);
    CHECK(s.at("over4") == 3);
    CHECK(s.at("median") == 3.0);                      // 0 1 1 5 6 20
    CHECK(s.at("p99").get<double>() == Approx(19.3));  // rank 4.95, between 6 and 20
    REQUIRE(s.at("largest").size() == 5);              // the step of 0 is not a step
    CHECK(s.at("largest")[0].at("time") == 30.3);
    CHECK(s.at("largest")[0].at("step") == 20.0);
    CHECK(s.at("largest")[1].at("time") == 30.4);
    CHECK(s.at("largest")[2].at("time") == 30.6);
    CHECK(api::lightStepsLine(s) == "light steps (of 255): p99 19.30, max 20.00 at 30.30 s, 3 over 4");
}

TEST_CASE("light steps: exactly 4 is not over 4, and only five are listed", "[api][light-steps]") {
    std::vector<double> b;
    for (int i = 0; i < 20; ++i) b.push_back(i % 2 == 0 ? 0.0 : 4.0);
    const auto s = api::lightStepsJson(b, 0.0, 10.0);
    CHECK(s.at("over4") == 0);
    CHECK(s.at("largest").size() == 5);
    CHECK(s.at("largest")[0].at("time") == 0.1); // equal steps: the earliest first
}

TEST_CASE("light steps: a constant sequence is 0 everywhere", "[api][light-steps]") {
    const auto s = api::lightStepsJson(std::vector<double>(50, 80.0), 0.0, 30.0);
    CHECK(s.at("median") == 0.0);
    CHECK(s.at("p99") == 0.0);
    CHECK(s.at("max") == 0.0);
    CHECK(s.at("over4") == 0);
    CHECK(s.at("largest").empty());
}

TEST_CASE("light steps: one frame, or none, has no steps: null, not 0", "[api][light-steps]") {
    CHECK(api::lightStepsJson(std::vector<double>{80.0}, 0.0, 30.0).is_null());
    CHECK(api::lightStepsJson({}, 0.0, 30.0).is_null());
    CHECK(api::lightStepsLine(nullptr).empty());
}

TEST_CASE("light steps: the cost of one frame", "[.][light-steps-cost]") {
    const auto hd = picture(1920 * 1080, {20, 90, 200});
    const auto uhd = picture(3840 * 2160, {20, 90, 200});
    BENCHMARK("1920x1080") { return api::meanBrightness(hd); };
    BENCHMARK("3840x2160") { return api::meanBrightness(uhd); };
}
