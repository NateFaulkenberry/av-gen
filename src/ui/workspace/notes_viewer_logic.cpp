#include "ui/workspace/notes_viewer_logic.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::ui::workspace {

ViewRect visiblePart(const ViewRect& visible, const ViewRect& image) {
    const float x0 = std::max(visible.x, image.x);
    const float y0 = std::max(visible.y, image.y);
    const float x1 = std::min(visible.x + visible.w, image.x + image.w);
    const float y1 = std::min(visible.y + visible.h, image.y + image.h);
    if (x1 <= x0 || y1 <= y0) {
        return {};
    }
    return {x0, y0, x1 - x0, y1 - y0};
}

bool pointerOnPicture(const ViewRect& visible, const ViewRect& image, float px, float py) {
    return visible.contains(px, py) && image.contains(px, py);
}

NoteDraft draftFromScreenGesture(const ViewRect& image, float sx0, float sy0, float sx1, float sy1, float minSpanPx,
                                 std::string source, std::optional<double> time) {
    const auto [u0, v0] = toImagePoint(image, sx0, sy0);
    const auto [u1, v1] = toImagePoint(image, sx1, sy1);
    const double minSpan = minSpanPx / std::max(1.0f, std::min(image.w, image.h));
    return draftFromGesture(u0, v0, u1, v1, minSpan, std::move(source), time);
}

ScreenPoint pinTip(const ViewRect& image, const Note& note) {
    const auto [x, y] = fromImagePoint(image, static_cast<float>(note.x), static_cast<float>(note.y));
    return {x, y};
}

ScreenPoint pinDisc(const ViewRect& image, const Note& note, float pinRadius) {
    const ScreenPoint tip = pinTip(image, note);
    return {tip.x, tip.y - pinRadius * 1.6f};
}

bool pinHit(const ViewRect& image, const Note& note, float pinRadius, float px, float py) {
    const ScreenPoint c = pinDisc(image, note, pinRadius);
    return std::hypot(px - c.x, py - c.y) <= pinRadius + 2.0f;
}

bool regionHit(const ViewRect& image, const Note& note, float pinRadius, float px, float py) {
    const ScreenPoint a = pinTip(image, note);
    const auto [bx, by] = fromImagePoint(image, static_cast<float>(note.x2), static_cast<float>(note.y2));
    return px >= a.x - pinRadius && px <= bx && py >= a.y - pinRadius && py <= by;
}

} // namespace avgen::ui::workspace
