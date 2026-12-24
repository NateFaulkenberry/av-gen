#pragma once

// The review viewer's pencil, without a window (ADR-3271).
//
// A DRAWING is one stroke a person made on a picture with D held: a freehand line, or (Shift+D) a straight arrow. It is
// stored as a note of kind "drawing" (notes_model.hpp) with its points in IMAGE coordinates (0..1 of the picture), so it
// stays on its detail through zoom, pan, resize and A/B. This file holds what is decided without ImGui:
//   - `tidyStroke`: the pointer's raw points, thinned (a point closer than `minGap` to the last is dropped, then
//     Ramer-Douglas-Peucker at `tolerance`), so a stroke is a few dozen points and not one per frame;
//   - `strokePolylines`: the lines a stroke is drawn with, in PIXELS of whatever surface draws it (the screen, or the
//     picture's own pixels): a freehand line smoothed (Chaikin), an arrow's shaft and two barbs;
//   - `paintStrokes`: the strokes painted onto an RGBA picture (the marked copy the assistant is sent), in the pencil's
//     colour with a thin dark outline so it reads on light, dark, red and orange pictures alike.
//
// ImGui-free: tests/unit/test_drawing_logic.cpp.

#include <cstdint>
#include <string>
#include <vector>

namespace avgen::ui::workspace {

struct DrawPt {
    float x = 0.0f;
    float y = 0.0f;
};

// The pencil's one colour (bright red) and the outline round it.
inline constexpr std::uint8_t kPenRed = 255;
inline constexpr std::uint8_t kPenGreen = 36;
inline constexpr std::uint8_t kPenBlue = 36;
inline constexpr std::uint8_t kOutlineLevel = 14;
// On screen: the stroke's width and the outline's extra width on each side, in points, whatever the zoom.
inline constexpr float kPenScreenWidth = 3.0f;
inline constexpr float kPenScreenOutline = 1.25f;
inline constexpr float kArrowHeadScreen = 16.0f;

// A stroke as stored: "line" or "arrow", and x0, y0, x1, y1, ... in image coordinates.
struct StrokeData {
    std::string shape = "line";
    std::vector<float> points;
};

[[nodiscard]] std::vector<DrawPt> pointsOf(const StrokeData& stroke);
[[nodiscard]] std::vector<float> flatten(const std::vector<DrawPt>& points);

// Raw pointer points (image coordinates) to the points kept. Always keeps the first and the last. `minGap` and
// `tolerance` are in image units (0..1).
[[nodiscard]] std::vector<DrawPt> tidyStroke(const std::vector<DrawPt>& raw, float minGap = 0.0015f,
                                             float tolerance = 0.0018f);

// A tidied line made smooth (Chaikin corner cutting, endpoints kept).
[[nodiscard]] std::vector<DrawPt> smoothPath(const std::vector<DrawPt>& points, int rounds = 2);

// The lines to draw a stroke with, in pixels: `origin` + point * `size` for each point. `headLength` is the arrowhead's
// barb length in the same pixels. A line of one point (a tap) becomes a dot (a zero-length line the caller caps round).
[[nodiscard]] std::vector<std::vector<DrawPt>> strokePolylines(const StrokeData& stroke, DrawPt origin, DrawPt size,
                                                               float headLength);

// A stroke worth keeping: a line that travelled at least `minTravel` (image units, either axis), or an arrow at least that
// long.
[[nodiscard]] bool strokeWorthKeeping(const StrokeData& stroke, float minTravel);

// The pen's width and arrowhead on a picture of this size (pixels): a constant fraction of the picture, so the marked copy
// looks like the screen did.
[[nodiscard]] float rasterWidth(std::uint32_t width, std::uint32_t height);
[[nodiscard]] float rasterHead(std::uint32_t width, std::uint32_t height);

// Paints the strokes onto `rgba` (width x height, 4 bytes a pixel, alpha kept): outlines first, then the colour.
void paintStrokes(std::vector<std::uint8_t>& rgba, std::uint32_t width, std::uint32_t height,
                  const std::vector<StrokeData>& strokes);

} // namespace avgen::ui::workspace
