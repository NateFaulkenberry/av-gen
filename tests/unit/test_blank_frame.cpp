// ADR-2445: the entirely-black check a render uses to refuse a frame the GPU only partly ran.

#include "app/gpu_time_watch.hpp"
#include "gpu/blank_frame.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <vector>

using namespace avgen;

TEST_CASE("a frame of colour zero is black whatever its alpha, and one lit pixel is not", "[blank-frame][adr2445]") {
    std::vector<std::uint8_t> a(4 * 3 * 4, 0);
    CHECK(gpu::isBlackFrame(4, 3, a));
    for (std::size_t i = 3; i < a.size(); i += 4) {
        a[i] = 255; // opaque black is still black
    }
    CHECK(gpu::isBlackFrame(4, 3, a));
    a[7 * 4 + 1] = 1; // one green value in one pixel
    CHECK_FALSE(gpu::isBlackFrame(4, 3, a));

    std::vector<float> f(4 * 3 * 4, 0.0f);
    CHECK(gpu::isBlackFrame(4, 3, f));
    f[11 * 4 + 2] = 0.001f;
    CHECK_FALSE(gpu::isBlackFrame(4, 3, f));
}

TEST_CASE("a frame with nothing read back is not called black", "[blank-frame][adr2445]") {
    CHECK_FALSE(gpu::isBlackFrame(0, 0, std::vector<std::uint8_t>{}));
    CHECK_FALSE(gpu::isBlackFrame(4, 3, std::vector<std::uint8_t>(8, 0))); // short buffer: another failure
}

TEST_CASE("a GPU time collapse is evidence only against a baseline of lit frames", "[blank-frame][adr2445]") {
    app::GpuTimeWatch w;
    // no history: nothing to compare with, so no evidence even for a time of zero
    w.record(0, 0.0);
    CHECK_FALSE(w.collapsed(0));
    for (std::uint64_t f = 1; f <= 5; ++f) {
        w.record(f, 480.0 + static_cast<double>(f));
        w.noteLit(f);
    }
    w.record(6, 200.0); // H7's bad frames: 180-210 ms against about 480
    CHECK(w.collapsed(6));
    w.record(7, 300.0); // a cheaper but healthy frame (above half the median)
    CHECK_FALSE(w.collapsed(7));
    CHECK_FALSE(w.collapsed(99)); // no reading for that frame: no evidence
    w.record(8, -1.0);            // unavailable timestamps are ignored
    CHECK_FALSE(w.collapsed(8));
}

TEST_CASE("a collapse in cheap frames is noise, not evidence", "[blank-frame][adr2445]") {
    app::GpuTimeWatch w;
    for (std::uint64_t f = 1; f <= 5; ++f) {
        w.record(f, 5.0); // a toy-sized frame: milliseconds
        w.noteLit(f);
    }
    w.record(6, 1.0); // a fifth of the median, but a cut to black on a cheap frame looks exactly like this
    CHECK_FALSE(w.collapsed(6));
}

namespace {
// What the output stage writes over a frame the scene drew nothing into: grain, clamped at zero, then the encode and dither.
std::vector<std::uint8_t> grainOverBlack(std::uint32_t w, std::uint32_t h, float grain, float dither, unsigned seed) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> u(0.0f, 1.0f);
    std::vector<std::uint8_t> a(static_cast<std::size_t>(w) * h * 4, 0);
    for (std::size_t i = 0; i < a.size(); i += 4) {
        const float n = std::max(0.0f, (u(rng) - 0.5f) * grain * 0.12f);
        const float enc = n <= 0.0031308f ? 12.92f * n : 1.055f * std::pow(n, 1.0f / 2.4f) - 0.055f;
        for (int c = 0; c < 3; ++c) {
            const float t = u(rng) + u(rng) - 1.0f;
            a[i + c] = static_cast<std::uint8_t>(std::clamp(enc * 255.0f + t * dither + 0.5f, 0.0f, 255.0f));
        }
        a[i + 3] = 255;
    }
    return a;
}
} // namespace

TEST_CASE("a frame of grain and dither over nothing is black, once the noise ceiling is allowed", "[blank-frame][adr2471]") {
    for (const auto [grain, dither] : {std::pair{0.1f, 0.0f}, std::pair{0.3f, 1.0f}, std::pair{1.0f, 2.0f}, std::pair{0.0f, 1.0f}}) {
        const auto frame = grainOverBlack(96, 54, grain, dither, 7);
        std::uint32_t peak = 0;
        for (std::size_t i = 0; i < frame.size(); i += 4) {
            peak = std::max<std::uint32_t>(peak, std::max({frame[i], frame[i + 1], frame[i + 2]}));
        }
        INFO("grain " << grain << " dither " << dither << " noise peak " << peak);
        const std::uint8_t ceiling = gpu::noiseCeiling8(grain, dither);
        CHECK(peak > 0);                                   // the premise: it is not exactly zero, so the old test said lit
        CHECK_FALSE(gpu::isBlackFrame(96, 54, frame));     // exact zero: the failure this ADR closes
        CHECK(gpu::isBlackFrame(96, 54, frame, ceiling));  // within the noise the stage can write: black
        CHECK(peak <= ceiling);
    }
    CHECK(gpu::noiseCeiling8(0.0f, 0.0f) == 0); // neither on: exact zero only
}

TEST_CASE("a dark but lit night frame is not black", "[blank-frame][adr2471]") {
    // a night sky: a dim gradient of 6..14 /255 with the same grain on it, and one star
    auto frame = grainOverBlack(96, 54, 0.1f, 1.0f, 11);
    const std::uint8_t ceiling = gpu::noiseCeiling8(0.1f, 1.0f);
    for (std::size_t i = 0; i < frame.size(); i += 4) {
        const auto lift = static_cast<std::uint8_t>(ceiling + 6 + (i / 4) % 8);
        for (int c = 0; c < 3; ++c) {
            frame[i + c] = static_cast<std::uint8_t>(std::max<int>(frame[i + c], lift));
        }
    }
    CHECK_FALSE(gpu::isBlackFrame(96, 54, frame, ceiling));
    // and a frame of noise with a single dim star above the ceiling is lit too
    auto noise = grainOverBlack(96, 54, 0.1f, 1.0f, 13);
    CHECK(gpu::isBlackFrame(96, 54, noise, ceiling));
    noise[100 * 4 + 1] = static_cast<std::uint8_t>(ceiling + 1);
    CHECK_FALSE(gpu::isBlackFrame(96, 54, noise, ceiling));
}
