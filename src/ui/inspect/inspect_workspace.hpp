#pragma once

// The Inspect workspace (ADR-2365..2368; plan section 5.3, A3 sections 4.2-4.5): drawn into the shell's `ws/inspect`
// dock tree.
//
//   ┌ Outline ──────────┐┌ Viewport ── [Editor viewpoint ▾] [Frame F] [Frame all ⇧F] ┐┌ Inspector ──────────┐
//   │ search · kinds    ││                                                          ││ name · kind · parent │
//   │ ▾ Objects  1,281  ││        the scene (Studio's canvas, picking, camera)        ││ Facts · Materials    │
//   │ ▸ Lights · Cameras││        "Where in frame?" outlined                         ││ Driven by · Where    │
//   │ Environment·Stems │└──────────────────────────────────────────────────────────┘│ [Edit][Ask art]      │
//   └───────────────────┘┌ Assets | Stems ───────────────────────────────────────────┐│ [Reveal][Copy id]    │
//                        └──────────────────────────────────────────────────────────┘└──────────────────────┘
//
// It never writes to the project: every Session call it makes is a read (inspect_model.hpp), the world editor runs
// read-only in its viewport, and navigation is Studio's own viewpoint (never `camera.set`).
// Editing is the Edit workspace's; the Edit button opens it on the same selection.

#include "ui/draft/draft_controls.hpp"
#include "ui/edit/handoff_logic.hpp"
#include "ui/editor_layout.hpp"
#include "ui/workspace/transport_strip.hpp"
#include "ui/inspect/inspect_model.hpp"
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
    // Edit: opens the Edit workspace on the editor `target` names (the same selection, the section that owns it).
    std::function<void(const edit::EditorTarget& target)> openInEdit;
    std::function<void(const std::string& reference)> askArtAgent;
    std::function<void(const std::filesystem::path& file)> reveal;
    std::function<void(const std::string& text)> copy;
    // C1 notes: the Note tool's button on the toolbar's line, and the pins, the tool and the compose window over the
    // picture (true while the pointer is on one of them, so the scene does not take the click). Create owns the notes.
    std::function<void()> notesToolbar;
    std::function<bool(const CanvasRect&)> notesOverlay;
    // Whether the transport is playing (the stem meters show what is heard: nothing while it is stopped or paused).
    std::function<bool()> transportPlaying;
    // The clean view's switch (no helpers drawn, no selecting in the picture), kept in the user's preferences.
    std::function<bool*()> cleanView;
    // The canvas's size in pixels (for render.probe's pixel rectangle).
    std::function<std::pair<int, int>()> canvasPixels;
    // ADR-2895: Studio's transport for the strip docked under the viewport (the same one Edit draws).
    workspace::TransportHooks transportHooks;
};

class InspectWorkspace {
public:
    // Which bottom tab is in front.
    enum class Bottom : std::uint8_t { Assets, Stems };

    InspectWorkspace(session::SessionClient& client, studio::StudioStore& store);
    // G-9: the outline's camera menu says what it did or why it could not here, beside the Cameras header.
    std::string cameraNote_;
    std::unique_ptr<workspace::TransportStrip> strip_; // ADR-2895
    bool stripSeen_ = false;
    void addCameraAtViewpoint(); // Camera > Add camera at the viewpoint, and the outline's menu

    InspectHost host;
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
    // The Edit button (E-13): opens Edit on what Inspect shows. False, with `say` set, when it cannot.
    bool pressEdit();
    // Opens an asset's detail in Inspect (never loads it).
    void openAsset(const std::string& id);
    // A note's target (C1, ADR-2368): the note's node, opened in Inspect (selected, revealed, Inspect shown). A note with
    // no node (unsnapped or removed) has nothing to open: Create does not offer it.
    struct NoteTarget {
        std::string node;
    };
    void openNote(const NoteTarget& target) { revealNode(target.node); }

    // ADR-2410: the Edit workspace reuses the outline and the viewport's toolbar, so it reads and draws them through these.
    // `update` keeps the model's reads current while Edit is the workspace too.
    void syncOutlineSelection(); // a selection made elsewhere is revealed in the outline
    void drawOutlinePanel() { drawOutline(); }
    bool hostedInEdit = false; // set by the Edit workspace while it draws this toolbar over its own canvas
    bool drawViewportOverlay(const CanvasRect& image); // true while the pointer is on the toolbar or a note
    void noteVisible(const Visible& v) { visible_ = v; }
    // The bottom tab the outline asked for (its "Audio stems" row), once.
    [[nodiscard]] std::optional<Bottom> takeBottomWanted() {
        auto out = bottomWanted_;
        bottomWanted_.reset();
        return out;
    }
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
    void drawNodeInspector(const SelectionRef& ref);
    void drawAssetDetail(const std::string& id);
    void drawStemDetail(const std::string& key);
    void drawHandoffs(const std::string& id, const std::string& file, const std::string& reference, bool editable);
    void drawAssets();
    void drawStems();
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
    std::optional<Bottom> bottomWanted_;
    std::string status_;
    bool tipShown_ = true; // the movement-keys line over the viewport
    std::map<std::string, double, std::less<>> meters_; // what each stem bar shows now (smoothed)
};

} // namespace avgen::ui::inspect
