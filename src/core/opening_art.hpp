#pragma once

// The projection's opening, as numbers and pixels (ADR-3459): the AV Gen logo drawn on the CPU from the time alone, so
// any thread can draw any moment of it and every output gets the same picture. The look and the times are the approved
// film's. Everything outside the logo's box is black.

#include <cstdint>
#include <vector>

namespace avgen::core {

// Seconds. The logo's own clock starts when the projection opens.
inline constexpr double kOpeningLogoSeconds = 4.0;  // its full length; it loops calmly after that
inline constexpr double kOpeningLogoOut = 0.8;      // how long it takes to go
inline constexpr double kOpeningSceneAfter = 0.5;   // from the logo's first going to the scene's first light
inline constexpr double kOpeningSceneIn = 2.0;

// How much of the logo is left, `seconds` after it began to go: 1 before, 0 when gone.
[[nodiscard]] double openingLogoKeep(double seconds);
// How much of the scene shows, `seconds` after it began to come: 0 before, 1 when whole.
[[nodiscard]] double openingSceneShown(double seconds);

class OpeningArt {
public:
    OpeningArt(int width, int height);

    // The box drawn into, in the picture's pixels. Every block is a whole number of pixels.
    struct Box {
        int x = 0, y = 0, width = 0, height = 0;
    };
    [[nodiscard]] const Box& box() const { return box_; }
    [[nodiscard]] int block() const { return block_; }

    // The box at `seconds`, as BGRA8 sRGB with alpha 255; `keep` of the logo (0..1). `stride` is in pixels.
    void draw(double seconds, double keep, std::uint32_t* out, int stride);

private:
    void drawOutlines(double seconds, std::uint32_t* out, int stride);
    void drawLetters(double seconds, double keep, std::uint32_t* out, int stride) const;
    void drawBars(double seconds, double loop, std::uint32_t* out, int stride) const;
    [[nodiscard]] const std::uint32_t* colours(int y) const { return strip_.data() + (y * 60 + 230) / 460; }

    int block_ = 0;
    int line_ = 0;     // the outlines' width
    int pad_ = 0;      // around the lettering
    int baseline_ = 0; // the bars' foot, from the lettering's top
    Box box_;
    std::vector<std::uint8_t> edges_;    // the lettering's outline, once
    std::vector<std::uint8_t> outlines_; // both outlines where they stand at `outlinesAt_`
    double outlinesAt_ = -1.0;
    std::vector<std::uint32_t> strip_; // this moment's colours along a row; the slant shifts it a row at a time
};

} // namespace avgen::core
