// A contact sheet and a lit plane (assets/contact_sheet.hpp): the pictures Create shows for a material and a board.

#include "assets/contact_sheet.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>

using namespace avgen;

namespace {

scene::TextureData solid(std::uint32_t w, std::uint32_t h, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    scene::TextureData t;
    t.width = w;
    t.height = h;
    t.data.resize(static_cast<std::size_t>(w) * h * 4);
    for (std::size_t i = 0; i < t.data.size(); i += 4) {
        t.data[i] = r;
        t.data[i + 1] = g;
        t.data[i + 2] = b;
        t.data[i + 3] = 255;
    }
    return t;
}

std::array<int, 3> at(const scene::TextureData& t, std::uint32_t x, std::uint32_t y) {
    const std::size_t i = (static_cast<std::size_t>(y) * t.width + x) * 4;
    return {t.data[i], t.data[i + 1], t.data[i + 2]};
}

} // namespace

TEST_CASE("contactSheet lays tiles in a grid, scaled to fit, on a dark ground", "[assets][contact-sheet]") {
    const scene::TextureData red = solid(64, 32, 255, 0, 0);
    const scene::TextureData blue = solid(16, 16, 0, 0, 255);
    const scene::TextureData green = solid(32, 64, 0, 255, 0);
    const scene::TextureData sheet = assets::contactSheet({&red, &blue, &green}, 40, 2, 4);
    CHECK(sheet.width == 4 + 2 * 44);
    CHECK(sheet.height == 4 + 2 * 44);
    CHECK(sheet.data.size() == static_cast<std::size_t>(sheet.width) * sheet.height * 4);
    CHECK(at(sheet, 4 + 20, 4 + 20) == std::array<int, 3>{255, 0, 0});          // the wide red tile's middle
    CHECK(at(sheet, 4 + 20, 4 + 2) != std::array<int, 3>{255, 0, 0});          // letterboxed: its top rows are ground
    CHECK(at(sheet, 4 + 44 + 20, 4 + 20) == std::array<int, 3>{0, 0, 255});     // the second tile, to its right
    CHECK(at(sheet, 4 + 20, 4 + 44 + 20) == std::array<int, 3>{0, 255, 0});     // the third, on the next row
    CHECK(assets::contactSheet({}, 40, 2).width == 0);
}

TEST_CASE("litPlane shades a base colour by its normal map: a tilted surface is darker than a flat one", "[assets][contact-sheet]") {
    const scene::TextureData base = solid(8, 8, 200, 200, 200);
    const scene::TextureData flatN = solid(8, 8, 128, 128, 255);
    const scene::TextureData tiltedAway = solid(8, 8, 255, 0, 128); // leaning right and down, away from the light
    const auto flat = assets::litPlane(base, &flatN, 16);
    const auto tilted = assets::litPlane(base, &tiltedAway, 16);
    CHECK(flat.width == 16);
    CHECK(at(flat, 8, 8)[0] > at(tilted, 8, 8)[0]);
    CHECK(at(assets::litPlane(base, nullptr, 16), 8, 8) == at(flat, 8, 8)); // no normal map: a flat surface
}
