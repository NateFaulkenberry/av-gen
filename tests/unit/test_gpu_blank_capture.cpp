// A capture that read back nothing must be called blank (ADR-2463).
#include "gpu/blank_capture.hpp"

#include <catch2/catch_test_macros.hpp>

namespace {
struct Image8 {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;
};
bool isBlankCapture(const Image8& i) { return avgen::gpu::isBlankCapture(i.width, i.height, i.rgba); }
} // namespace

namespace {
Image8 filled(std::uint32_t w, std::uint32_t h, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
    Image8 im;
    im.width = w;
    im.height = h;
    im.rgba.resize(static_cast<std::size_t>(w) * h * 4);
    for (std::size_t i = 0; i < im.rgba.size(); i += 4) {
        im.rgba[i] = r;
        im.rgba[i + 1] = g;
        im.rgba[i + 2] = b;
        im.rgba[i + 3] = a;
    }
    return im;
}
} // namespace

TEST_CASE("A capture of transparent black is blank", "[capture][blank]") {
    CHECK(isBlankCapture(filled(64, 32, 0, 0, 0, 0)));
}

TEST_CASE("A capture of one flat opaque colour is blank", "[capture][blank]") {
    CHECK(isBlankCapture(filled(64, 32, 10, 10, 13, 255)));
}

TEST_CASE("A capture with alpha 0 everywhere is blank even if the colours vary", "[capture][blank]") {
    Image8 im = filled(8, 8, 0, 0, 0, 0);
    im.rgba[4] = 200;
    CHECK(isBlankCapture(im));
}

TEST_CASE("A capture with one different pixel is not blank", "[capture][blank]") {
    Image8 im = filled(64, 32, 10, 10, 13, 255);
    im.rgba[(5 * 64 + 7) * 4] = 11;
    CHECK_FALSE(isBlankCapture(im));
}

TEST_CASE("An empty or short capture is blank", "[capture][blank]") {
    CHECK(isBlankCapture(Image8{}));
    Image8 im;
    im.width = 4;
    im.height = 4;
    im.rgba.resize(8);
    CHECK(isBlankCapture(im));
}
