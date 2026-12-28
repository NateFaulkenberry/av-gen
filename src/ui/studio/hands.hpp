#pragma once

// What the person's hands are doing in this Dear ImGui frame, for work that waits for them (ADR-3351).

namespace avgen::ui::studio {

struct Hands {
    bool held = false;  // a mouse button is down: a click or a drag
    bool input = false; // anything was pressed, moved, scrolled or typed this frame
};

[[nodiscard]] Hands handsNow();

} // namespace avgen::ui::studio
