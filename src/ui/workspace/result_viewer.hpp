#pragma once

// The result viewer's window half (C1; ADR-2360): draws `ResultViewer`'s state (result_viewer_logic.hpp) into the
// current ImGui window. Single, A|B wipe (a draggable divider), side by side and flip (Space), with one zoom and pan
// shared by A and B (wheel zooms at the cursor, drag pans, double-click fits). Stills only; a clip shows in the rail.
//
// THE NOTES' HOOK. Notes are pinned to what the viewer shows, drawn over each image it shows:
//   - `overlay` is called once per pane, after the image and before the viewer's own captions, with a `ViewerPane`:
//     the card (its job id, path, moment and manifest facts), the pane's screen rectangle (the clip) and the screen
//     rectangle of the WHOLE image, which may extend past the pane when zoomed. `toImagePoint` / `fromImagePoint`
//     (result_viewer_logic.hpp) turn a screen point into the image's 0..1 coordinates and back, so a note stored in
//     image coordinates stays on its detail through every mode, zoom and pan.
//   - ADR-2650: the left button on the picture is the notes' (a click pins, a drag boxes); each pane says so in
//     `ViewerPane::marking`. The viewer keeps the left button only on the wipe's divider; the right or middle button
//     pans, the wheel zooms, F fits and 1 is 1:1 (a double-click no longer fits: its first click is a pin).
//   - `panes()` is what the last `draw` showed, for hit tests in the notes' own input handling (the pane under the
//     pointer, and whether that image is A or B).
//   - `state().a` / `.b` name the shown results; `showMoment` (logic) opens the newest iteration against the previous
//     at a named moment: the revision flow's entry.
//
// Image textures come from a kit ImageCache sized for the viewer (large slots), never one texture per image.

#include "ui/kit/image_cache.hpp"
#include "ui/workspace/result_viewer_logic.hpp"

#include <imgui.h>

#include <functional>
#include <string>
#include <vector>

namespace avgen::ui::workspace {

struct ViewerPane {
    char role = 'A';              // 'A' or 'B'
    const ResultCard* card = nullptr;
    ViewRect pane;                // the pane's screen rectangle (what the image is clipped to)
    ViewRect image;               // the whole image's screen rectangle (may extend past `pane`)
    std::uint32_t sourceWidth = 0;  // the file's own pixel size (0 until its image is ready)
    std::uint32_t sourceHeight = 0;
    bool ready = false;           // the image is drawn (false: loading, or it failed)
    bool marking = false;         // a left press on the picture this frame is the notes' (not the divider's)
    // The pointer is on the viewer's stage. Asked of the stage item, not the window: the stage is a button, so it is the
    // ACTIVE item from the frame it is pressed, and `IsWindowHovered()` answers false then (ADR-2670).
    bool hovered = false;
};

class ResultViewer {
public:
    kit::ImageCache* images = nullptr; // the viewer's cache; null: the pictures stay placeholders
    // The notes' hook (see the top of this file).
    std::function<void(ImDrawList&, const ViewerPane&)> overlay;

    [[nodiscard]] ViewerState& state() { return state_; }
    [[nodiscard]] const ViewerState& state() const { return state_; }
    [[nodiscard]] const std::vector<ViewerPane>& panes() const { return panes_; }
    // The pointer was over the viewer's stage in the last `draw` (the notes' keys, Delete and Esc, are the viewer's then).
    [[nodiscard]] bool hovered() const { return hovered_; }
    // A project switch: forget the pair and the view.
    void reset() { state_ = {}; panes_.clear(); }

    // The viewer's controls, on the caller's line (ADR-2671): the mode, the A and B pickers while comparing, and the zoom
    // button right-aligned, `reserveRight` points short of the region's right edge (room the caller keeps there).
    void drawControls(const std::vector<ResultGroup>& groups);
    float reserveRight = 0.0f;
    // Draws the picture into the current window at the cursor, `size` big. `groups` are the rail's groups as drawn now.
    void draw(const std::vector<ResultGroup>& groups, ImVec2 size);

private:
    void oneToOneView();
    void drawPane(ImDrawList& dl, const ViewRect& pane, const ViewRect& visible, const ResultCard* card, char role,
                  bool rightAlign);
    void picker(const char* id, char role, const std::vector<ResultGroup>& groups, const std::string& current,
                float width);

    ViewerState state_;
    std::vector<ViewerPane> panes_;
    bool hovered_ = false;
    bool marking_ = false;
    enum class Drag : std::uint8_t { None, Pan, Divider } drag_ = Drag::None;
    int dragButton_ = 0; // the ImGuiMouseButton the drag is on
};

} // namespace avgen::ui::workspace
