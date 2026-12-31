#pragma once

// ADR-2665: the drawn half of the selectable text flow (text_flow_logic has the layout and the selection maths).
// One selection exists in the whole app at a time, like a browser page's: press-drag selects, double-click a word,
// triple-click a block, Shift-click extends, Cmd+A over a flow takes all of it, Cmd+C copies, Esc or a click
// elsewhere clears, and the right-click menu has Copy and Select All. The mouse wheel passes through to the
// scrolling parent.

#include "ui/kit/text_flow_logic.hpp"

#include <string>
#include <vector>

using ImU32 = unsigned int;

namespace avgen::ui::kit {

// Draws `blocks` at the cursor, `width` wide, in `colour` (inline code and the code block in the text colour on a
// raised chip). `id` must be stable for the same text: the layout is cached under it, and the selection names it.
// `whole`, when given, is what Copy takes with nothing selected (several flows can make one message); else the flow.
// A span with a `link` is drawn as one and clicked like one: the link clicked this frame is returned ("" for none).
// `drawn`, when given, gains where each linked or crossed-out word was drawn (for a test).
struct FlowDrawnWord {
    std::string link; // "" for a word only crossed out
    bool gone = false;
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    float lineY = 0.0f; // the top of its underline, or of the line through it when gone
};
std::string textFlow(const std::string& id, const std::vector<FlowBlock>& blocks, float width, ImU32 colour,
                     const std::string* whole = nullptr, std::vector<FlowDrawnWord>* drawn = nullptr);
// One paragraph of plain text (no markdown).
void textFlow(const std::string& id, const std::string& text, float width, ImU32 colour,
              const std::string* whole = nullptr);
// The height textFlow will take, for a parent that lays rows out before drawing them.
[[nodiscard]] float textFlowHeight(const std::string& id, const std::vector<FlowBlock>& blocks, float width);

// True while a flow holds a non-empty selection: Cmd+C and Cmd+A are then the flow's, not the shell's Edit commands.
[[nodiscard]] bool textFlowHasSelection();
void clearTextFlowSelection();

} // namespace avgen::ui::kit
