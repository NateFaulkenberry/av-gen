#pragma once

// The notes' geometry in the result viewer, without a window (C1; ADR-2360 amendment, "Notes in the viewer").
//
// A note lives in IMAGE coordinates (0..1 of the picture), so it follows the picture through zoom, pan, wipe and side by
// side. The viewer hands the notes each pane's visible rectangle (what the image is clipped to) and the whole image's
// rectangle (which may extend past the pane when zoomed); everything the notes decide about the pointer is here:
//   - `pointerOnPicture`: the pointer is on the part of the picture that is showing (inside both rectangles);
//   - `draftFromScreenGesture`: a press and a release in screen points become a draft in image coordinates;
//   - `pinTip`, `pinDisc`, `regionHit`, `pinHit`: where a note is on screen and whether the pointer is on it. The overlay
//     draws and hit-tests through the same functions, so what is drawn is what can be clicked.
//
// ImGui-free: tests/unit/test_notes_viewer_logic.cpp.

#include "ui/workspace/notes_model.hpp"
#include "ui/workspace/result_viewer_logic.hpp"

#include <optional>
#include <string>

namespace avgen::ui::workspace {

// The part of `image` that shows in `visible`; empty (w or h 0) when none does.
[[nodiscard]] ViewRect visiblePart(const ViewRect& visible, const ViewRect& image);
// The pointer (screen points) is on that part.
[[nodiscard]] bool pointerOnPicture(const ViewRect& visible, const ViewRect& image, float px, float py);

// A press at (sx0, sy0) and a release at (sx1, sy1), screen points, on `image`: the draft in image coordinates (clamped
// to the picture). `minSpanPx` is the travel below which it is a pin.
[[nodiscard]] NoteDraft draftFromScreenGesture(const ViewRect& image, float sx0, float sy0, float sx1, float sy1,
                                               float minSpanPx, std::string source, std::optional<double> time);

struct ScreenPoint {
    float x = 0.0f;
    float y = 0.0f;
};
// The pin's tip (the point itself) and the centre of its numbered disc, which stands above the tip.
[[nodiscard]] ScreenPoint pinTip(const ViewRect& image, const Note& note);
[[nodiscard]] ScreenPoint pinDisc(const ViewRect& image, const Note& note, float pinRadius);
// The pointer is on the pin's disc (a little slack), or inside a region's box (with its number disc's corner).
[[nodiscard]] bool pinHit(const ViewRect& image, const Note& note, float pinRadius, float px, float py);
[[nodiscard]] bool regionHit(const ViewRect& image, const Note& note, float pinRadius, float px, float py);

} // namespace avgen::ui::workspace
