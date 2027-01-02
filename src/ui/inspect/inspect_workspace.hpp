#pragma once

// The Inspect workspace (ADR-2365..2368; plan section 5.3, A3 sections 4.2-4.5; Edit folded in by ADR-2940): drawn into the
// shell's `ws/inspect` dock tree. The place for looking at the scene and changing it.
//
//   ┌ Outline | Layers ─┐┌ Viewport ── [viewpoint ▾] [Frame] [Clean] [Keys] [Note] ── gizmo ┐┌ Inspector ───────────┐
//   │ search · kinds    ││                                                                 ││ name · kind          │
//   │ ▾ Objects  1,281  ││        the scene (Studio's canvas, picking, camera)             ││ ▸ About              │
//   │ ▸ Lights · Cameras││        "Where in frame?" outlined                               ││ ▾ Values (editable)  │
//   │ Environment·Stems │└─────────────────────────────────────────────────────────────────┘│ Light · Camera · ... │
//   └───────────────────┘┌ Assets | Stems | Problems | History | Timeline ──────────────────┐│ [Ask art][Reveal]    │
//                        └─────────────────────────────────────────────────────────────────┘└──────────────────────┘
//
// Every change is one Session call (one undo step); the editing half (the inspector's rows, Problems, History,
// Timeline, the Stems tab's controls) is `EditorSurface`, drawn into Inspect's windows by the application's editor.
// The viewport's navigation is Studio's own viewpoint (never `camera.set`); the Layers panel is the Draft view's
// `hidden` list (view.set_mode): session state, never in the project, never in the undo history.

#include "ui/draft/draft_controls.hpp"
#include "ui/edit/pointer_editor.hpp"
#include "ui/gizmo.hpp"
#include "ui/editor_layout.hpp"
#include "ui/workspace/transport_strip.hpp"
#include "ui/inspect/inspect_model.hpp"
#include "ui/ui_logic.hpp"
#include "scene/camera_rig.hpp"

#include <imgui.h>

#include <array>
#include <chrono>
#include <optional>
#include <utility>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace avgen::ui::inspect {

// What the workspace needs from Studio. All Studio-owned; none of it is a Session call.
struct InspectHost {
    // The canvas, docked at `node`; `overlay` draws over the image rectangle.
    std::function<void(ImGuiID node, const std::function<bool(const CanvasRect&)>& overlay)> drawCanvas;
    // The viewpoint (ADR-391): what the canvas shows, whether an output forces the film, and the authored rigs.
    std::function<scene::ViewportView()> view;
    std::function<bool()> viewForced;
    std::function<std::vector<scene::CameraRig>()> rigs;
    std::function<void(scene::ViewportView)> setView;
    // F and Shift-F: frame the selection, or everything.
    std::function<void(bool all)> frame;
    // G-9: where the viewport looks now (eye, target), for Place at the viewpoint. Studio's own state, not a Session call.
    std::function<std::optional<std::pair<std::array<float, 3>, std::array<float, 3>>>()> viewpoint;
    // Handoffs.
    std::function<void(const std::string& reference)> askArtAgent;
    std::function<void(const std::filesystem::path& file)> reveal;
    std::function<void(const std::string& text)> copy;
    // C1 notes: the pins, the Space gesture and the compose window over the picture (true while the pointer is on one
    // of them, so the scene does not take the click). Create owns the notes.
    std::function<bool(const CanvasRect&)> notesOverlay;
    // The viewport menu's "Add note here": a note at this screen point of the picture, its field open.
    std::function<void(const CanvasRect&, float x, float y)> noteHere;
    // Whether the transport is playing (the stem meters show what is heard: nothing while it is stopped or paused).
    std::function<bool()> transportPlaying;
    std::function<bool()> liveInputOpen; // ADR-3445
    // The clean view's switch (no helpers drawn, no selecting in the picture), kept in the user's preferences.
    std::function<bool*()> cleanView;
    // The editor's gizmo mode (Move, Rotate, Scale): the toolbar's three buttons set it. Null: no gizmo.
    std::function<ui::GizmoMode*()> gizmoMode;
    // The canvas's size in pixels (for render.probe's pixel rectangle).
    std::function<std::pair<int, int>()> canvasPixels;
    // ADR-2895: Studio's transport for the strip docked under the viewport (the same one Edit draws).
    workspace::TransportHooks transportHooks;
};

// The editing half of Inspect, drawn into its windows (implemented by workspace::InspectEditor). Every call is made
// inside the window it draws into; the frame brackets the whole set so the property rows are read once a frame.
class EditorSurface {
public:
    virtual ~EditorSurface() = default;
    virtual void beginFrame() = 0;
    virtual void endFrame() = 0;
    // The selection's editable inspector. `about` draws the About section's facts (Inspect's own, read-only), `after` what
    // follows the selection's own sections (the hand-offs; null when there are none).
    virtual void drawInspector(const std::function<void()>& about, const std::function<void()>& after) = 0;
    virtual void drawStems() = 0;    // the main track, meters, per-stem gain / offset / role, feeds and tempo
    virtual void drawProblems() = 0; // Validate and the findings, each with Go to
    virtual void drawHistory() = 0;
    virtual void drawTimeline() = 0;
};

class InspectWorkspace {
public:
    // Which bottom tab is in front.
    enum class Bottom : std::uint8_t { Assets, Stems, Problems, History, Timeline };

    InspectWorkspace(session::SessionClient& client, studio::StudioStore& store);
    // The Timeline tab's seeks go out through the transport strip under the viewport; a project change forgets a pending one.
    void seek(double seconds) { strip_->seek(seconds); }
    void resetTransport() { strip_->reset(); }
    // G-9: the outline's camera menu says what it did or why it could not here, beside the Cameras header.
    std::string cameraNote_;
    std::unique_ptr<workspace::TransportStrip> strip_; // ADR-2895
    bool stripSeen_ = false;
    void addCameraAtViewpoint(); // Camera > Add camera at the viewpoint, and the outline's menu

    InspectHost host;
    // The editing half: the editable inspector and the Stems, Problems, History and Timeline tabs. Null: read-only facts.
    EditorSurface* editor = nullptr;
    // 114 D2: the Draft view's switch, badge, popover and still, drawn in the viewport overlay (Inspect and Edit share it).
    draft::DraftControls* draft = nullptr;

    // Every frame, whichever workspace shows: the model's reads for what is visible (nothing when Inspect is not
    // current, except Go to's finder while the palette asks).
    void update(Clock::time_point now);
    // The workspace body.
    void draw(ImGuiID dockspace, bool rebuildLayout);

    // Go to Anything and notes (ADR-2368).
    void find(char prefix, const std::string& text, Clock::time_point now) {
        model_.find(prefix, text, now);
        findAskedFrame_ = frame_;
    }
    // Selects `node`, reveals it in the outline and shows Inspect. A note's "open its node" lands here (C1 calls it).
    void revealNode(const std::string& node);
    // Opens an asset's detail in Inspect (never loads it).
    void openAsset(const std::string& id);
    // A note's target (C1, ADR-2368): the note's node, opened in Inspect (selected, revealed, Inspect shown). A note with
    // no node (unsnapped or removed) has nothing to open: Create does not offer it.
    struct NoteTarget {
        std::string node;
    };
    void openNote(const NoteTarget& target) { revealNode(target.node); }

    void syncOutlineSelection(); // a selection made elsewhere is revealed in the outline
    bool drawViewportOverlay(const CanvasRect& image); // true while the pointer is on the toolbar or a note
    // What is heard from a stem now (0..1, smoothed), or nothing while the transport is stopped or the stem is unread.
    [[nodiscard]] std::optional<double> stemMeter(const std::string& key, double gainDb);
    [[nodiscard]] InspectModel& model() { return model_; }
    [[nodiscard]] OutlineView& outlineView() { return view_; }
    // The outline's search, as if typed (the demo and a capture use it).
    void setOutlineSearch(const std::string& text);
    // The asset browser's search, as if typed, in the "All visible" scope, brought to the front.
    void searchAssets(const std::string& text);
    void showBottom(Bottom b) { bottomWanted_ = b; }
    // For the gate log: what the last frame drew.
    [[nodiscard]] std::size_t outlineRowsDrawn() const { return rowsDrawn_; }

private:
    void buildLayout(ImGuiID dockspace);
    void keepViewportInCentre();
    int assetsFrontFrames_ = 0; // frames left in which Assets is asked to be the front tab after a layout build
    void drawOutline();
    void drawOutlineRows();
    void drawRigMenu(const scene::CameraRig& rig);
    void drawInspector();
    void drawAbout(const SelectionRef& ref);
    void drawLayers();
    void drawNodeInspector(const SelectionRef& ref);
    void drawNodeHandoffs(const SelectionRef& ref);
    void drawAssetDetail(const std::string& id);
    void drawStemDetail(const std::string& key);
    void drawHandoffs(const std::string& id, const std::string& file, const std::string& reference);
    void drawAssets();
    InspectModel model_;
    studio::StudioStore* store_;
    session::SessionClient* client_ = nullptr;
    OutlineView view_;
    std::uint64_t seenSelection_ = 0;
    std::string scrollTo_;
    std::uint64_t generation_ = 0;
    std::uint64_t frame_ = 0;
    std::uint64_t findAskedFrame_ = 0;
    Visible visible_; // last frame's
    std::size_t rowsDrawn_ = 0;
    char search_[128] = {};
    char assetSearch_[128] = {};
    std::string assetKind_; // empty: every kind
    std::string selectedReference_; // the picked row in the References group (its path)
    std::optional<Bottom> bottomWanted_;
    std::string status_;
    bool lightsOpen_ = false; // the outline's other sections
    bool camerasOpen_ = false;
    bool stemsOpen_ = false;
    bool tipShown_ = true; // the movement-keys line over the viewport
    float toolbarRest_ = 0.0f; // the controls' width after the viewpoint, with every word, as last drawn
    ContextClickTracker contextClick_; // a right-click on the picture opens the menu; a right-drag does not
    ImVec2 menuAt_{};                   // where that right-click landed
    std::map<std::string, double, std::less<>> meters_; // what each stem bar shows now (smoothed)
};

} // namespace avgen::ui::inspect
