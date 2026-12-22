#pragma once

// One result card of Create's rail, drawn and clicked (ADR-2360; ADR-2730): the thumbnail (a still's own picture, or a
// frame of a clip's video), the badges, the title and who made it. A click shows a still or a clip in the viewer as A;
// Shift-click compares against it as B. Free of the workspace so the real-input tests click the same card a person does.

#include "ui/workspace/create_results_logic.hpp"
#include "ui/workspace/result_viewer_logic.hpp"

#include <map>
#include <string>
#include <string_view>

namespace avgen::ui::kit {
class ImageCache;
} // namespace avgen::ui::kit

namespace avgen::ui::workspace {

class NotesController;

struct ResultCardEnv {
    kit::ImageCache* images = nullptr; // thumbnails (null: the kind's icon)
    ViewerState* viewer = nullptr;     // the pair the click picks
    NotesController* notes = nullptr;  // the small numbered marks on a thumbnail (null: none)
    // The Studio E2E's read: each card whose thumbnail is on screen this frame, and whether its picture was drawn.
    std::map<std::string, bool>* thumbsDrawn = nullptr;
};

// Draws `card` at the cursor, `width` wide, as one button (its id is "##card").
void drawResultCard(const ResultCard& card, float width, const ResultCardEnv& env);

// The longest prefix of `text` (one line) that fits `width`, with an ellipsis when cut.
[[nodiscard]] std::string fitLine(std::string_view text, float width);

} // namespace avgen::ui::workspace
