#pragma once

// The notes' surfaces (C1; plan sections 5.2 and 11; ADR-2277 amendment; ADR-2650): everything about notes that draws.
//
// ADR-2650: a note goes straight onto the picture. A click on a result in the viewer pins, a drag boxes, and a small
// field opens next to the mark, already focused: type, Enter adds (Esc drops; clicking away keeps words). No Note
// button before it, no window after it. The node under the mark is found while the person types; when the answer comes
// after the add it is recorded as a snap on the added note.
//
//   - the VIEWPORT (Inspect's picture): its left button is the scene's, so the Note tool is a toggle there (the toolbar's
//     Note button, or N); with it on, the same click / drag and the same field;
//   - the RESULT VIEWER: marking is its left button (the wipe's divider excepted); a click on a note selects it, a
//     double-click edits its words in the field, Delete removes the selected one;
//   - the notes LIST in Create: numbered rows with jump-to (the moment, the node), Open in Inspect, snap and unsnap,
//     in-place edit (double-click the words), resolve and delete; a time note in an inline row; the notes an iteration
//     addressed, offered to resolve.
//
// The data and its rules are `NotesModel` (notes_model.hpp) through `CreateModel`, which writes the journal; the field's
// rules are `InlineComposer` (notes_compose_logic.hpp). This class holds only what is on screen.

#include "ui/session/gates.hpp"
#include "ui/session/session_client.hpp"
#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_results_logic.hpp"
#include "ui/workspace/notes_compose_logic.hpp"
#include "ui/workspace/notes_overlay.hpp"
#include "ui/workspace/result_viewer.hpp"

#include <imgui.h>

#include <array>
#include <map>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::kit {
class ImageCache;
} // namespace avgen::ui::kit

namespace avgen::ui::workspace {

// What the notes need from Studio. All Studio-owned; the engine is reached only through the session client.
// Inspect's 3D notes: what is under a point of the picture.
struct SceneHit {
    std::array<double, 3> world{};
    std::string node; // the object under the point, or empty
};

struct NotesHost {
    // Only the Inspect viewport answers these (null elsewhere: a note there is a 2D mark on the picture).
    // What is under (u, v), 0..1 of the picture: the world point and the object.
    std::function<bool()> sceneMode; // true while the viewport shown is Inspect's
    std::function<std::optional<SceneHit>(double u, double v)> sceneAt;
    // Where a world point is on the picture, 0..1; nothing when it is behind the camera or outside the picture.
    std::function<std::optional<std::array<double, 2>>(const std::array<double, 3>& world)> sceneProject;
    // Bring a scene note's place into view (the camera glides to it).
    std::function<void(const std::array<double, 3>& world, const std::string& node)> frameScene;
    // Clean view: the marks over the picture are not drawn.
    std::function<bool()> hideMarks;
    std::function<bool(const std::string& node)> nodeExists; // null: every node exists
    std::function<void(const std::string& node)> openInInspect; // select it, reveal it, show Inspect (D1's openNote)
    std::function<void(double seconds)> seekTo;                // move the transport
    // ADR-2730: show the clip `job` with its playhead on `frame` (a listed clip note's go-to).
    std::function<void(const std::string& job, std::uint64_t frame)> seekClip;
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
    // How many marks the viewport drew last frame (the E2E suite asks; the clean view draws none).
    [[nodiscard]] int marksDrawn() const { return marksDrawn_; }
    // The toolbar's Note button (inside the viewport's overlay, on the toolbar's line).
    void drawToolbar();
    // The pins over the viewport picture, the tool (N toggles it) and the field. True while the pointer is on a note or
    // on the field (the scene must not take the click).
    bool drawViewport(const CanvasRect& image);
    // The id target's answer for the last `pickViewport`: the node under the point, or none.
    void viewportPicked(const std::string& node, bool hit);

    // ---- Create ----------------------------------------------------------------------------------------------------
    // The notes list, at most `maxHeight` tall, under the viewer: a header (the count, Time note, Resolved, and Request
    // revision while notes are open) and the rows. Draws nothing without a project, and nothing while there are no notes
    // (ADR-2671: the picture teaches the first one).
    void drawSection(float maxHeight);
    // Opens the time note field at the playhead (the section's Time note, and the Results menu's).
    void beginTimeNote();
    // Resolved notes are listed and drawn too (the section's Resolved, and the Results menu's).
    [[nodiscard]] bool& showResolved() { return showResolved_; }
    // Small numbered marks on a result card's thumbnail (the picture's rectangle on screen).
    void drawMarks(ImDrawList* list, const CanvasRect& picture, const std::string& job);
    // ---- the result viewer (ADR-2360 amendment; ADR-2650) --------------------------------------------------------------
    // Wire `viewer.overlay` to this. The notes pinned to a pane's result are drawn in image coordinates over it, so they
    // follow zoom, pan, wipe and side by side; a click on the picture pins, a drag boxes (when the pane says the left
    // button is the notes'), snapped through `render.probe` at that result's own moment.
    void drawViewerPane(ImDrawList& list, const ViewerPane& pane);
    // The viewer's menu "Add note here": a pin on `job`'s picture at the screen point (x, y), opened on its next draw.
    void requestPin(const std::string& job, float x, float y);
    // The field of a note made in the viewer, and the viewer's note keys (Delete, Esc); each frame after the viewer is
    // drawn.
    void drawViewerField(const ResultViewer& viewer);
    // The inline field is open (a new mark's, or an edit's).
    [[nodiscard]] bool composing() const { return field_.has_value(); }
    // A node answer is still out for the field or for a note already added.
    [[nodiscard]] bool snapPending() const;

    // ---- scripts and captures ----------------------------------------------------------------------------------------
    void select(const std::string& id) { selected_ = id; }
    [[nodiscard]] const std::string& selected() const { return selected_; }
    // A finished gesture, scripted (a capture, a demo), on the viewport's picture: the press at (x0, y0), the release at
    // (x1, y1), normalised. It goes through the field: the mark is made, `text` is typed and Enter pressed; the note is
    // added at once and its snap follows (`snapPending`). Logs what it did.
    void scriptGesture(double x0, double y0, double x1, double y1, const std::string& text);
    // The same, on `card`'s picture as the viewer shows it: normalised image coordinates.
    void scriptPaneGesture(const ResultCard& card, double x0, double y0, double x1, double y1, const std::string& text);
    // A capture: the field open on `card`'s picture at (x, y) with `text` typed and not yet added.
    void scriptOpenField(const ResultCard& card, double x, double y, const std::string& text);
    // A time note at `seconds` (or at the playhead when negative), added at once.
    std::string scriptTimeNote(double seconds, const std::string& text);

private:
    struct ResultView {
        std::string job, file, sha, title;
        bool current = false;
        std::optional<double> time;
    // The clip shown as A last frame: a time note made then is on it (its frame and project moment).
    struct ClipNow {
        ResultView view;
        int stamp = 0;
    };
    std::optional<ClipNow> clipNow_;
        std::optional<std::int64_t> frame; // a clip's frame (ADR-2730)
        std::optional<double> clipTime;
        double aspect = 0.0; // the picture's width over height when known (a viewer pane knows it); 0: look it up
    };
    enum class Surface : std::uint8_t { Viewport, Pane, List };
    // What the open field needs besides its words and draft (`composer_`): where it is, and the node question.
    struct Field {
        Surface surface = Surface::Viewport;
        std::array<char, 512> text{};
        bool focus = true;      // focus the words on the next frame
        bool script = false;    // a scripted gesture: never drawn
        double timeTo = 0.0;    // a time note's range end; 0: none
        bool pickPending = false;
        std::string pickWhy;    // why nothing was snapped
        session::CallHandle probe;
        ResultView target;      // the result a pane note is on
    };
    // A node answer for a note already added (the field closed before the answer came).
    struct LateSnap {
        std::string noteId;
        session::CallHandle probe;
        NotePoint point;
    };

    // Opens the field for a new mark (the open one ends as a blur first) and asks for the node under it.
    void beginField(NoteDraft draft, Surface surface, const ResultView* target = nullptr);
    // Opens the field on an existing note's words.
    void beginEdit(const Note& note, Surface surface);
    // Ends the field and does what it says (add, edit, nothing).
    void finishField(ComposeEnd how);
    // Applies an ended field's outcome; `field` is the field it came from (its node question moves to the note).
    void apply(const ComposeOutcome& outcome, Field& field);
    void startPick();
    [[nodiscard]] static ResultView viewFor(const ResultCard& card);
    // The floating field next to its mark, kept inside `bounds`; true while the pointer is on it.
    bool drawField(Surface surface, const ViewRect& bounds, ScreenPoint at);
    // The time note's field, inline at the top of the list.
    void drawListField();
    void drawRow(const Note& note, float width);
    [[nodiscard]] std::vector<const Note*> shown() const;
    [[nodiscard]] bool exists(const std::string& node) const { return !host.nodeExists || host.nodeExists(node); }
    [[nodiscard]] double now() const { return host.playhead ? host.playhead() : 0.0; }

    NoteTool viewportTool_;
    struct PendingPin {
        std::string job;
        ImVec2 at;
    };
    std::optional<PendingPin> pendingPin_; // the viewer's menu asked for a pin at this screen point of this result
    NoteTool paneTool_;       // the viewer's gesture: always on (ADR-2650)
    char paneOwner_ = 0;      // the viewer pane ('A' or 'B') a gesture started on; 0: none
    InlineComposer composer_;
    int marksDrawn_ = 0;
    std::vector<Note> sceneMarks_; // this frame's scene notes, placed on the picture
    std::optional<Field> field_;
    std::vector<LateSnap> lateSnaps_;
    std::string viewportPickFor_; // the added note the viewport's pick answers for; "" for none
    bool pickAsked_ = false;      // a viewport pick is out
    // Last frame's geometry, so the field hangs from its mark: the viewport's picture, and each result's image and pane.
    ViewRect viewportImage_;
    struct PaneRect {
        ViewRect image;   // the whole image
        ViewRect visible; // the pane it is clipped to
        int frame = -1;   // the frame it was drawn in (ImGui's frame count)
    };
    std::map<std::string, PaneRect> paneRects_; // by the result's job
    std::string selected_;
    std::string editing_;
    std::array<char, 1024> editText_{};
    bool editFocus_ = false;
    bool showResolved_ = false;
};

} // namespace avgen::ui::workspace
