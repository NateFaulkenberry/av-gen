#pragma once

// The AV Gen logo, once (ADR-3459): the lettering in blocks on a 46 x 10 grid, two offset outlines behind it, and a row
// of sound bars under it. The start's splash and the projection's opening both draw from this. Lengths are in blocks.

#include <array>
#include <cmath>
#include <cstddef>
#include <string_view>

namespace avgen::core::logo {

inline constexpr int kColumns = 46;
inline constexpr int kRows = 10;
inline constexpr int kBars = kColumns; // one under each column
inline constexpr double kBaseline = 21.4;
inline constexpr double kTallestBar = 5.4;
inline constexpr double kOutlineAlpha = 0.6;

struct Offset {
    double x, y;
};
inline constexpr std::array<Offset, 2> kOutlines{{{0.8, 1.2}, {0.4, 0.6}}}; // the further one first

namespace detail {
struct Glyph {
    std::array<std::string_view, 5> rows; // each two blocks high
};
inline constexpr Glyph kA{{".XXXXX.", "XX...XX", "XXXXXXX", "XX...XX", "XX...XX"}};
inline constexpr Glyph kV{{"XX....XX", "XX....XX", "XX....XX", ".XX..XX.", "..XXXX.."}};
inline constexpr Glyph kG{{".XXXXXX.", "XX......", "XX..XXXX", "XX....XX", ".XXXXXX."}};
inline constexpr Glyph kE{{"XXXXXXX", "XX.....", "XXXXX..", "XX.....", "XXXXXXX"}};
inline constexpr Glyph kN{{"XXX...XX", "XXXX..XX", "XX.XX.XX", "XX..XXXX", "XX...XXX"}};
} // namespace detail

using Cells = std::array<std::array<bool, kRows>, kColumns>; // [column][row]

constexpr Cells lettering() {
    using namespace detail;
    Cells cells{};
    std::size_t x = 0;
    for (const Glyph* g : {&kA, &kV, static_cast<const Glyph*>(nullptr), &kG, &kE, &kN}) {
        if (g == nullptr) {
            x += 4; // the space
            continue;
        }
        const std::size_t width = g->rows[0].size();
        for (std::size_t r = 0; r < 5; ++r) {
            for (std::size_t c = 0; c < width; ++c) {
                if (g->rows[r][c] == 'X') {
                    cells[x + c][2 * r] = true;
                    cells[x + c][2 * r + 1] = true;
                }
            }
        }
        x += width + 1;
    }
    return cells;
}

inline double barHeight(int i) {
    return kTallestBar * (0.25 + 0.75 * std::abs(std::sin(i * 1.7) * std::cos(i * 0.61 + 0.4)));
}

// The gradient's colours, 0-255 sRGB. 0..1 is the logo's own, left to right; the last three lead through the greens
// back to the first, for a sweep that never ends.
struct Stop {
    double at;
    double r, g, b;
};
inline constexpr std::array<Stop, 9> kStops{{{0.0, 0x00, 0xf0, 0xff},
                                             {0.2, 0x00, 0xa8, 0xff},
                                             {0.38, 0x6a, 0x5c, 0xff},
                                             {0.6, 0xff, 0x5c, 0xff},
                                             {0.82, 0xff, 0x9a, 0xb0},
                                             {1.0, 0xff, 0xef, 0x80},
                                             {1.14, 0xb4, 0xff, 0x87},
                                             {1.28, 0x5f, 0xff, 0x9a},
                                             {1.5, 0x00, 0xf0, 0xff}}};
inline constexpr std::size_t kOwnStops = 6; // of them, the logo's own

} // namespace avgen::core::logo
