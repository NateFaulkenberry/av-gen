// ADR-2445: the entirely-black check a render uses to refuse a frame the GPU only partly ran.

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
