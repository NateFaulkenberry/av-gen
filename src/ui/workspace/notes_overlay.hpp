#pragma once

// Notes drawn over a picture (C1; plan section 5.2). Standalone: the functions take the picture's rectangle on screen
// and a time, and nothing else about where the picture comes from, so the viewport, a result image and the result
// viewer's panes (wipe, side by side) all draw notes the same way.
//
//   drawNotesOverlay(list, rect, notes, model, {time, ...})   numbered pins and boxes, a node tag on the one selected
//   NoteTool::update(rect, hovered, source, time)             the gesture: a click pins, a drag boxes; a finished one is
//                                                             returned as a `NoteDraft`
//
// The pin's number is the note's number in the notes list (`NotesModel::numberOf`). A pin whose node was removed is
// drawn hollow; a resolved or sent note is dimmed. Coordinates are normalised to the rectangle given.

#include "ui/editor_layout.hpp"
#include "ui/workspace/notes_model.hpp"
#include "ui/workspace/result_viewer_logic.hpp"

#include <imgui.h>

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::workspace {

struct NotesOverlayOptions {
    double time = 0.0;   // the moment the picture shows
    double window = 1.0; // seconds either side of a note's own moment it still shows; huge: always (a result image)
    std::string selectedId;
    std::function<bool(const std::string&)> nodeExists; // null: every node exists
    bool interactive = true; // hit-test the pointer and report the hovered note
    float pinRadius = 11.0f;
    // The part of the picture that is showing (the result viewer, zoomed: the pane), screen points; w == 0: all of it.
    // Drawing is clipped to it and only the pointer inside it can hit a note.
    float visibleX = 0.0f, visibleY = 0.0f, visibleW = 0.0f, visibleH = 0.0f;
};

struct NotesOverlayResult {
    std::string hovered; // the note under the pointer, "" for none
    std::string clicked; // the note the pointer clicked this frame (left button), "" for none
};

// Draws the notes in `notes` that show at `options.time` over `image` (screen points). Time notes (no point) show as
// small numbered chips along the bottom edge. Returns what the pointer is on.
NotesOverlayResult drawNotesOverlay(ImDrawList* list, const CanvasRect& image, const std::vector<const Note*>& notes,
                                    const NotesModel& model, const NotesOverlayOptions& options);

// The Note tool's gesture on a picture. `active` is the tool being on; while it is, the owner keeps the left button
// from the scene (camera, picking).
// The mark of a note still being written (its field is open): a region as the saved note draws it (accent outline and the
// 0.12 fill), a pin as its point. Clipped to the picture; `visible` (when w > 0) clips further to the pane's visible part.
void drawDraftMark(ImDrawList* list, const CanvasRect& image, const NoteDraft& draft, const ViewRect& visible = {});

// The note gesture's modifier is down: Cmd alone (ADR-3373). ImGui calls it Ctrl (it swaps the two on macOS); Shift or
// Option with it is some other gesture's.
[[nodiscard]] inline bool noteModifierHeld(const ImGuiIO& io) {
    return io.KeyCtrl && !io.KeySuper && !io.KeyShift && !io.KeyAlt;
}

class NoteTool {
public:
    bool active = false;
    // Call every frame while active, inside the window the picture is in. `hovered`: the pointer is on the picture and
    // on nothing above it. Draws the rubber band while dragging. Returns the draft when a gesture finishes; Esc cancels.
    [[nodiscard]] std::optional<NoteDraft> update(const CanvasRect& image, bool hovered, const std::string& source,
                                                  std::optional<double> time);
    [[nodiscard]] bool dragging() const { return dragging_; }

private:
    bool dragging_ = false;
    ImVec2 start_{};
};

} // namespace avgen::ui::workspace
