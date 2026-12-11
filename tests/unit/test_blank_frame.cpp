// ADR-2445: the entirely-black check a render uses to refuse a frame the GPU only partly ran.

#include "app/gpu_time_watch.hpp"
#include "gpu/blank_frame.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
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
