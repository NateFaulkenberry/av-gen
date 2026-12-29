// ADR-3374: the mip chains built on worker threads, and the table that replaced `pow` in the sRGB encode, give the bytes
// that were uploaded before.

#include "core/image_mips.hpp"
#include "core/mip_prep.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <vector>

using namespace avgen;

namespace {

std::vector<std::uint8_t> noise(std::uint32_t w, std::uint32_t h, std::uint32_t seed) {
    std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4);
    for (std::uint8_t& b : out) {
        seed = seed * 1103515245U + 12345U;
        b = static_cast<std::uint8_t>(seed >> 16U);
    }
    return out;
}

// The formula the table stands for.
std::uint8_t encodeByFormula(float c) {
    c = std::clamp(c, 0.0f, 1.0f);
    const float s = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
    return static_cast<std::uint8_t>(std::lround(s * 255.0f));
}

} // namespace

TEST_CASE("The sRGB encode is the formula's byte at every boundary", "[mips]") {
    // Every float in [0, 1] was compared once (1,065,353,217, no difference); here the places a table can be wrong: each
    // byte's first float and its neighbours, every bucket's edge, and outside the range.
    const std::uint32_t one = std::bit_cast<std::uint32_t>(1.0f);
    std::size_t wrong = 0;
    const auto check = [&](float c) { wrong += image::linearToSrgb8(c) != encodeByFormula(c) ? 1 : 0; };
    for (int byte = 1; byte < 256; ++byte) {
        std::uint32_t lo = 0;
        std::uint32_t hi = one;
        while (lo < hi) {
            const std::uint32_t mid = lo + (hi - lo) / 2;
            if (encodeByFormula(std::bit_cast<float>(mid)) >= byte) {
                hi = mid;
            } else {
                lo = mid + 1;
            }
        }
        for (std::uint32_t bits = lo - 64; bits <= lo + 64 && bits <= one; ++bits) {
            check(std::bit_cast<float>(bits));
        }
    }
    for (std::uint32_t edge = 1U << 16U; edge < one; edge += 1U << 16U) {
        check(std::bit_cast<float>(edge - 1));
        check(std::bit_cast<float>(edge));
    }
    for (const float c : {0.0f, -0.0f, -1.0f, 1.0f, 1.0000001f, 2.0f, 1e30f}) {
        check(c);
    }
    CHECK(wrong == 0);
}

TEST_CASE("Mip chains built on worker threads are the chains built in one", "[mips]") {
    struct Image {
        std::uint32_t w, h;
        bool srgb;
    };
    const std::vector<Image> images{{512, 512, true}, {512, 256, false}, {333, 7, true}, {1, 1, false}, {1, 64, true}};
    std::vector<std::vector<std::uint8_t>> level0;
    std::vector<image::MipSource> sources;
    for (std::size_t i = 0; i < images.size(); ++i) {
        level0.push_back(noise(images[i].w, images[i].h, static_cast<std::uint32_t>(i + 1)));
    }
    for (std::size_t i = 0; i < images.size(); ++i) {
        sources.push_back({&level0[i], images[i].w, images[i].h, images[i].srgb});
    }
    sources.push_back({}); // a slot with nothing to build
    image::MipPrep prep(sources, 3);
    prep.wait();
    REQUIRE(prep.ready());
    for (std::size_t i = 0; i < images.size(); ++i) {
        CHECK(prep.chain(i) == image::mipChainRgba8(level0[i], images[i].w, images[i].h, images[i].srgb));
    }
    CHECK(prep.chain(images.size()).empty());
}

TEST_CASE("Dropping a mip prep while it works stops it", "[mips]") {
    const std::vector<std::uint8_t> big = noise(2048, 2048, 9);
    const std::vector<image::MipSource> sources(200, image::MipSource{&big, 2048, 2048, true});
    const auto began = std::chrono::steady_clock::now();
    { const image::MipPrep prep(sources, 2); }
    // Finishing would be 200 chains: seconds on any machine. Stopping is at most a level each.
    CHECK(std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count() < 1.0);
}
