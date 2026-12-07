#pragma once

// The notes' surfaces (C1; plan sections 5.2 and 11; ADR-2277 amendment): everything about notes that draws.
//
//   - the Note tool and the pins over the VIEWPORT (Inspect's picture): a click pins, a drag boxes, and the point (or the
//     box's centre) snaps to the node under it, picked through the id target the viewport pick uses;
//   - the notes LIST in Create: numbered rows with jump-to (the moment, the node), Open in Inspect, snap and unsnap,
//     edit, resolve and delete; "Add time note"; the notes an iteration addressed, offered to resolve;
//   - a window to put notes on a RESULT image (a pin or a box over its picture), snapped through `render.probe` at the
//     result's own moment. The result viewer (wipe, side by side) draws the same notes with `drawNotesOverlay`.
//
// The data and its rules are `NotesModel` (notes_model.hpp) through `CreateModel`, which writes the journal. This class
// holds only what is on screen: the tool, the note being composed, which row is selected, which is being edited.

#include "ui/session/gates.hpp"
#include "ui/session/session_client.hpp"
#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_results_logic.hpp"
#include "ui/workspace/notes_overlay.hpp"
#include "ui/workspace/result_viewer.hpp"

#include <imgui.h>

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace avgen::ui::kit {
class ImageCache;
} // namespace avgen::ui::kit

namespace avgen::ui::workspace {

// What the notes need from Studio. All Studio-owned; the engine is reached only through the session client.
struct NotesHost {
    std::function<bool(const std::string& node)> nodeExists; // null: every node exists
    std::function<void(const std::string& node)> openInInspect; // select it, reveal it, show Inspect (D1's openNote)
    std::function<void(double seconds)> seekTo;                // move the transport
    std::function<double()> playhead;                          // the transport's position, seconds
    std::function<std::string()> selectedNode;                 // the one selected node, "" for none
    // Ask the viewport's id target which node is under (u, v), 0..1 of the picture. The answer comes back through
    // `NotesController::viewportPicked` (the next frame, when the pick has read back).
    std::function<void(double u, double v)> pickViewport;
    std::function<void()> requestRevision;                     // Create's Request revision, with the person's words
    std::function<session::Gate()> revisionGate;
};

class NotesController {
public:
    NotesHost host;
    CreateModel* model = nullptr;
    session::SessionClient* client = nullptr;
    kit::ImageCache* images = nullptr;

    // Every frame, whichever workspace shows: finishes a result pick.
    void update();
    // A project switch: forget what is on screen.
    void reset();

    // ---- the viewport ----------------------------------------------------------------------------------------------
    [[nodiscard]] bool toolActive() const { return viewportTool_.active; }
    void setToolActive(bool on) { viewportTool_.active = on; }
    // The toolbar's Note button (inside the viewport's overlay, on the toolbar's line).
    void drawToolbar();
    // The pins over the viewport picture, the tool and the note being composed. True while the pointer is on a note or
    // on the compose window (the scene must not take the click).
    bool drawViewport(const CanvasRect& image);
    // The id target's answer for the last `pickViewport`: the node under the point, or none.
    void viewportPicked(const std::string& node, bool hit);

    // ---- Create ----------------------------------------------------------------------------------------------------
    // The notes list, at most `maxHeight` tall; draws nothing without a project.
    void drawSection(float maxHeight);
    // Small numbered marks on a result card's thumbnail (the picture's rectangle on screen).
    void drawMarks(ImDrawList* list, const CanvasRect& picture, const std::string& job);
    // The result window: open it for `card`, draw it every frame.
    void openResult(const ResultCard& card);
    void drawResultWindow();
    // ---- the result viewer (ADR-2360 amendment: notes in the viewer) -------------------------------------------------------
    // Wire `viewer.overlay`, `viewer.claimsInput` and `viewer.toolbarExtra` to these. The notes pinned to a pane's result
    // are drawn in image coordinates over it, so they follow zoom, pan, wipe and side by side; the Note tool pins and
    // boxes on the pane under the pointer, snapped through `render.probe` at that result's own moment.
    void drawViewerPane(ImDrawList& list, const ViewerPane& pane);
    [[nodiscard]] bool viewerClaimsInput() const { return paneTool_.active; }
    void drawViewerToolbar();
    void setViewerToolActive(bool on) { paneTool_.active = on; }
    [[nodiscard]] bool viewerToolActive() const { return paneTool_.active; }
    // The compose window of a note started in the viewer; call each frame after the viewer is drawn.
    void drawViewerCompose();
    [[nodiscard]] bool resultOpen() const { return result_.open; }
    [[nodiscard]] bool composing() const { return compose_.has_value(); }

    // ---- scripts and captures ----------------------------------------------------------------------------------------
    void select(const std::string& id) { selected_ = id; }
    [[nodiscard]] const std::string& selected() const { return selected_; }
    // A finished gesture, scripted (a capture, a demo): the press at (x0, y0), the release at (x1, y1), normalised, with the
    // words already typed. The note is added once its node is known, so the real pick runs. `onResult`: on the open result
    // window's picture rather than the viewport's. Logs what it did.
    void scriptGesture(double x0, double y0, double x1, double y1, const std::string& text, bool onResult);
    // The same, on `card`'s picture as the viewer shows it (a capture): normalised image coordinates.
    void scriptPaneGesture(const ResultCard& card, double x0, double y0, double x1, double y1, const std::string& text);
    // A time note at `seconds` (or at the playhead when negative), added at once.
    std::string scriptTimeNote(double seconds, const std::string& text);

private:
    struct ResultView {
        bool open = false;
        std::string job, file, sha, title;
        bool current = false;
        std::optional<double> time;
        bool timeKnown = false;
        double aspect = 0.0; // the picture's width over height when known (a viewer pane knows it); 0: look it up
    };
    enum class Surface : std::uint8_t { Viewport, Result, Pane, List };
    struct Compose {
        NoteDraft draft;
        std::array<char, 1024> text{};
        ImVec2 at{};            // where the window opens, screen points
        Surface surface = Surface::Viewport; // the surface the gesture was on (a time note is the list's)
        bool pickPending = false;
        std::string pickWhy;    // why nothing was snapped
        bool focus = true;
        double timeTo = 0.0;    // a time note's range end; 0: none
        bool script = false;    // a scripted gesture: added when the pick answers, never shown
        std::string scriptText;
        session::CallHandle probe;
        ResultView target; // the result a result-surface note is on (the window's, or the viewer pane's)
    };

    void beginCompose(NoteDraft draft, Surface surface, ImVec2 at, const ResultView* target = nullptr);
    [[nodiscard]] static ResultView viewFor(const ResultCard& card);
    // The compose window, when the note being composed belongs to `surface`; true while the pointer is on it.
    bool drawCompose(Surface surface);
    void startResultPick();
    void finishScript(); // adds the scripted note, once the pick has answered
    void drawRow(const Note& note, float width);
    [[nodiscard]] std::vector<const Note*> shown() const;
    [[nodiscard]] bool exists(const std::string& node) const { return !host.nodeExists || host.nodeExists(node); }
    [[nodiscard]] double now() const { return host.playhead ? host.playhead() : 0.0; }

    NoteTool viewportTool_;
    NoteTool resultTool_;
    NoteTool paneTool_;     // the Note tool in the result viewer
    char paneOwner_ = 0;    // the viewer pane ('A' or 'B') a gesture started on; 0: none
    std::optional<Compose> compose_;
    ResultView result_;
    std::string selected_;
    std::string editing_;
    std::array<char, 1024> editText_{};
    bool showResolved_ = false;
    bool pickAsked_ = false; // a viewport pick is out
};

} // namespace avgen::ui::workspace
