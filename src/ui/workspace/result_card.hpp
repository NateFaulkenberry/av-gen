#pragma once

// One result card of Create's rail, drawn and clicked (ADR-2360; ADR-2730): the thumbnail (a still's own picture, or a
// frame of a clip's video), the badges, the title and who made it. A click shows a still or a clip in the viewer as A;
// Shift-click compares against it as B. Free of the workspace so the real-input tests click the same card a person does.

#include "ui/workspace/create_results_logic.hpp"
#include "ui/workspace/result_viewer_logic.hpp"

#include <filesystem>
#include <functional>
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
    // The same for tests: what each card's Final or Preview label says and where it was drawn.
    struct Label {
        std::string text;
        float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    };
    std::map<std::string, Label>* labelsDrawn = nullptr;
    // The card menu's "Reveal in Finder": the host shows this card's own file (the same seam as the viewer's menu).
    std::function<void(const std::filesystem::path& file)> reveal;
};

// Draws `card` at the cursor, `width` wide, as one button (its id is "##card").
void drawResultCard(const ResultCard& card, float width, const ResultCardEnv& env);

// The longest prefix of `text` (one line) that fits `width`, with an ellipsis when cut.
[[nodiscard]] std::string fitLine(std::string_view text, float width);

} // namespace avgen::ui::workspace
