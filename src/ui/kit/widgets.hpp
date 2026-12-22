#pragma once

// The kit's components (ADR-2292; plan section 6, A4 section 4.3). Each draws one thing the same way everywhere, from
// the palette's roles and the tokens' metrics; none holds state beyond the frame.

#include "ui/session/gates.hpp"

#include <imgui.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace avgen::ui::kit {

// A small rounded label: a status chip, a badge. `fill` 0 draws an outlined chip. Returns true when clicked.
bool chip(const char* id, std::string_view text, ImU32 fill, ImU32 textColour, const char* tooltip = nullptr);

// The busy glyph (a loader ring) that turns, one turn a second, for something running. `busyGlyph` is an item of the glyph's
// size at the cursor in the current text colour; `busyGlyphAt` draws it on a list at a point. `busyAngle` is the angle (radians)
// of the last glyph drawn and `busyDrawCount` how many have been drawn: what the E2E suite reads to see it turn.
void busyGlyph();
void busyGlyphAt(ImDrawList* dl, ImVec2 at, ImU32 colour);
[[nodiscard]] float busyAngle();
[[nodiscard]] std::size_t busyDrawCount();

// A menu item bound to a gate: drawn disabled with the gate's reason (and "try again when...") in the tooltip, a
// lock glyph when Locked, not drawn when Hidden. Returns true when chosen.
bool gatedMenuItem(const char* label, const char* shortcut, const session::Gate& gate, const bool* checked = nullptr);
// A button the same way.
bool gatedButton(const char* label, const session::Gate& gate, ImVec2 size = ImVec2(0, 0));
// The gate's tooltip on the last item, when it is not Enabled.
void gateTooltip(const session::Gate& gate);

// The labelled empty state a region shows until it has content: a title, a sentence on what will be here and what to
// do next. Centred in the available region.
void emptyState(const char* icon, std::string_view title, std::string_view body);

// An error the person can act on: the message, its recovery, and the code and JSON pointer in small type.
void errorBlock(std::string_view code, std::string_view message, std::string_view recovery,
                std::string_view pointer = {});

// A segmented control: one of `count` labels, the selected one filled. Disabled segments carry their reason.
// Returns the index clicked, or -1.
struct Segment {
    const char* label;
    bool enabled = true;
    bool visible = true;
    const char* reason = nullptr;
    const char* tooltip = nullptr;
};
int segmented(const char* id, const Segment* segments, int count, int selected);

// Text in the mono face (values, times, revisions).
void monoText(std::string_view text, ImU32 colour = 0);

} // namespace avgen::ui::kit
