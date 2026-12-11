#pragma once

// The Edit workspace's frame (ADR-2410; plan Phase E, E-2): drawn into the shell's `ws/edit` dock tree.
//
//   ┌ Outline (Inspect's) ─┐┌ Viewport ── [Editor viewpoint ▾] [Frame] ── gizmo ───────┐┌ Inspector ───────────────────┐
//   │ search · kinds       ││                                                          ││ name · kind                  │
//   │ ▾ Objects            ││          Studio's canvas (Primary role)                  ││ ▾ Values                     │
//   │ Lights · Cameras     ││                                                          ││  density  ▮▮▮▯▯ 0.42 ~0.51 ◆ ⇄ ↺│
//   │ Environment          │└──────────────────────────────────────────────────────────┘│                              │
//   │                      │┌ ▶ ■ ⏮ ⏭  0:42.10 / 3:51  ════●════════  loop  1x  vol ──┐│                              │
//   └──────────────────────┘└──────────────────────────────────────────────────────────┘└──────────────────────────────┘
//   ┌ [Timeline] [Modulation] [Audio] [History] [Problems] ─────────────────────────────────────────────────────────────┐
//   └───────────────────────────────────────────────────────────────────────────────────────────────────────────────────┘
//
// The frame is the host: it reuses Inspect's outline and the one selection, it holds the one row reader and the one row
// gesture the property rows share (ui/kit/row_session.hpp), it draws the transport strip, and it hosts the bottom tabs.
// The inspector's sections (node, light, environment, material, camera) and the Timeline, Modulation and Audio tabs
// arrive in later pieces; until then the inspector lists the selection's own parameters as property rows, and those
// tabs say where the work is done today.
//
// Every write is a Session call: a drag is one `GestureTransaction` (one history entry), a seek is
// `sequencer.set_playhead`, a jump in History is the edit system's. The workspace never calls the engine itself except
// through `EditHost`, which is Studio's own transport (play, pause, stop, loop, rate, volume).

#include "app/edit_system.hpp"
#include "ui/edit/document_edit.hpp"
#include "ui/edit/effects_logic.hpp"
#include "ui/edit/handoff_logic.hpp"
#include "ui/edit/history_model.hpp"
#include "ui/edit/inspector_sections.hpp"
#include "ui/edit/param_search.hpp"
#include "ui/edit/problems_model.hpp"
#include "ui/edit/transport_logic.hpp"
#include "ui/editor_layout.hpp"
#include "ui/inspect/inspect_workspace.hpp"
#include "ui/kit/property_row.hpp"
#include "ui/kit/row_session.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/edit_tab_env.hpp"
#include "ui/workspace/modulation_tab.hpp"

#include <imgui.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::workspace {

class AudioTab;    // edit_audio_tab.hpp (E-7)
class TimelineTab; // edit_timeline_tab.hpp (E-8)
class DirectionSection; // edit_direction.hpp (E-14)

enum class EditTab : std::uint8_t { Timeline, Modulation, Audio, History, Problems };
[[nodiscard]] const char* editTabName(EditTab tab);

// What the workspace needs from Studio. All Studio-owned; none of it is a Session call.
struct EditHost {
    // The canvas, with `overlay` drawn over the image rectangle (the viewpoint menu, the frame buttons).
    std::function<void(const std::function<bool(const CanvasRect&)>& overlay)> drawCanvas;
    // Studio's own transport.
    std::function<edit::TransportFacts()> transport;
    std::function<void()> play;
    std::function<void()> pause;
    std::function<void()> stop;
    std::function<void(bool)> setLoop;
    std::function<void(double)> setRate;
    std::function<void(float)> setVolume;
    // The row menu and the history.
    std::function<void(const std::string& text)> copy;
    std::function<void(const std::string& parameterPath)> midiLearn;
    std::function<bool()> midiAvailable;
    std::function<std::size_t(std::size_t depth)> jumpTo; // EditSystem::jumpTo
    // The native file dialog for an audio file; the answer (empty: cancelled) comes on a later frame (E-7).
    std::function<void(std::function<void(std::string)>)> pickAudioFile;
    // Where Edit cannot write yet: the Advanced workspace.
    std::function<void()> openAdvanced;
    // G-9: Re-cut (the director cuts the film again from its saved settings), and whether it can right now.
    std::function<void()> recutDirector;
    std::function<session::Gate()> recutGate;
    // Go to for an editor in another workspace (Inspect's Assets, Render, Advanced): switches to it.
    std::function<void(edit::Workspace)> openWorkspace;
};

class EditWorkspace {
public:
    EditWorkspace(session::SessionClient& client, studio::StudioStore& store, inspect::InspectWorkspace& inspect);
    ~EditWorkspace();

    EditHost host;
    // The one undo history and its saved marker (the person's and the assistant's edits share it).
    app::EditSystem* edits = nullptr;

    // Every frame, whichever workspace shows: reads for what is visible, a project change forgets the last project's.
    void update(std::chrono::steady_clock::time_point now);
    // The workspace body.
    void draw(ImGuiID dockspace, bool rebuildLayout);

    // Brings a bottom tab to the front.
    void showTab(EditTab tab) { tabWanted_ = tab; }
    [[nodiscard]] EditTab tab() const { return tab_; }
    // Brings one of the Timeline tab's lists to the front ("shots", "markers", "keys"): a capture asks.
    void showTimelineList(const std::string& name);
    // The `document.patch` findings (an applied or dry-run patch): shown in Problems until the next Validate.
    void notePatchFindings(const nlohmann::json& findings) { (void)problems_.setPatch(findings); }
    // Runs Validate now (the button's call). False when its gate refuses it. The one place `project.validate` is
    // called: when it becomes a cancellable job, only `validate` and its completion change.
    bool validate();
    // Opens the editor `target` names, through the pointer table's answer: selects what it names in the one selection,
    // brings the bottom tab forward, or asks Studio for the other workspace. Returns the note to show ("" when it
    // opened). The caller shows the Edit workspace.
    std::string open(const edit::EditorTarget& target);
    [[nodiscard]] const std::string& goToNote() const { return goToNote_; }

    [[nodiscard]] edit::ProblemsModel& problems() { return problems_; }
    [[nodiscard]] kit::RowGesture& gesture() { return gesture_; }
    [[nodiscard]] kit::RowReader& reader() { return reader_; }
    // For the gate log and a capture: what the last frame drew.
    [[nodiscard]] std::size_t rowsDrawn() const { return drawnRows_.size(); }
    // The nth property row of the last frame (a capture or a script drags it), or empty.
    [[nodiscard]] std::string firstRowPath(int n) const {
        return n >= 0 && static_cast<std::size_t>(n) < drawnRows_.size() ? drawnRows_[static_cast<std::size_t>(n)] : std::string{};
    }
    [[nodiscard]] std::size_t historyRows() const { return history_.rows.size(); }

private:
    void buildLayout(ImGuiID dockspace);
    // The inspector (edit_inspector.cpp; ADR-2422, E-3).
    void drawInspector();
    void drawInspectorHeader(const edit::Owner& subject);
    void drawSearchBox();
    void drawGroupBrowser();
    void drawSearchResults(kit::PropertyRowEnv& env);
    void drawSection(const edit::InspectorSection& section, kit::PropertyRowEnv& env, bool defaultOpen = true);
    void drawRowSpec(const edit::RowSpec& spec, kit::PropertyRowEnv& env);
    void drawNodeSections(const std::string& node, kit::PropertyRowEnv& env);
    void drawLightSections(const std::string& name, kit::PropertyRowEnv& env);
    void drawCameraSection(kit::PropertyRowEnv& env);
    // G-9: a camera of the scene's collection other than the film's own (selected in the outline).
    void drawRigView(const std::string& name);
    [[nodiscard]] bool isRigName(const std::string& name);
    void drawEnvironmentSection(kit::PropertyRowEnv& env);
    // The selected owner's effect stack (edit_effects.cpp; ADR-2462, E-14).
    void drawEffectsSection(const edit::Owner& subject, kit::PropertyRowEnv& env);
    void applyEffectPatch(const edit::EffectPatch& patch);
    void drawLightActions(const edit::Owner& subject);
    void serviceLightOp();
    void startLightOp(int kind, const std::string& name, const std::string& arg);
    void setOnce(const std::string& path, float value, const std::string& label);
    [[nodiscard]] edit::Owner inspectedOwner() const;
    void drawTransport();
    void drawBottomTab(EditTab tab);
    void drawHistory();
    void drawProblems();
    void drawNotYet(const char* what, const char* where);
    void ensureTabs();
    void applyRowAction(kit::RowAction action, const std::string& path);
    void goTo(const edit::Problem& problem);
    void notePatchRefused(const nlohmann::json& findings);
    void readRoutes();
    void readOpenedWarnings();
    void refreshHistory();
    void seek(double seconds);
    [[nodiscard]] edit::PointerContext pointerContext() const;
    [[nodiscard]] edit::CheckedAt checkedAt() const;

    session::SessionClient* client_;
    studio::StudioStore* store_;
    inspect::InspectWorkspace* inspect_;

    kit::RowReader reader_;
    kit::RowGesture gesture_;
    edit::ParamSearch search_;     // the selection's own parameters (a node's, a light's, the camera's)
    edit::ParamSearch typed_;      // the inspector's search box
    char searchBuf_[128] = {};
    std::string browseGroup_;     // 'Browse by group': the legacy Parameters list, one group at a time
    std::vector<std::string> extraPolls_; // read but not drawn (the camera's mode)
    // A light's add, remove, rename or duplicate (document.patch, one undo entry each)
    struct LightOp {
        int kind = 0; // 0 none, 1 remove, 2 rename, 3 duplicate
        std::string name;
        std::string arg;
        session::CallHandle get; // document.get {scene}, for the index
    } lightOp_;
    std::string lightNote_;
    std::string rigNote_;
    float rigLens_ = 0.0f;
    std::string rigLensFor_;
    char renameBuf_[128] = {};
    std::string renameFor_;
    edit::ProblemsModel problems_;
    std::vector<std::string> drawnRows_;
    std::string focusPath_;      // a parameter Go to or a search opened: shown first
    std::string searchedFor_;    // what the inspector's parameter feed is aimed at
    std::uint64_t generation_ = 0;

    // routes (modulation.list)
    const nlohmann::json* routesFrom_ = nullptr;
    std::optional<session::RevisionKey> routesKey_;
    // the open project's warnings (project.get_state)
    const nlohmann::json* warningsFrom_ = nullptr;
    std::uint64_t warningsGeneration_ = 0;

    // bottom tabs
    EditTab tab_ = EditTab::Timeline;
    std::optional<EditTab> tabWanted_;
    ModulationTab modulation_; // E-6: the routes, a depth gesture, create and remove

    // history
    edit::HistoryView history_;
    std::uint64_t historyRevision_ = ~std::uint64_t{0};
    std::optional<std::uint64_t> historySaved_;
    std::string historyNote_;

    // problems
    session::CallHandle validateCall_;
    std::string goToNote_;

    // transport
    edit::SeekCoalescer seeks_;
    session::CallHandle seekCall_;
    bool scrubbing_ = false;
    double scrubSeconds_ = 0.0;
    std::string transportNote_;
    session::CallHandle keyCall_;
    std::string rowNote_;

    // the Audio and Timeline tabs (ADR-2427), made on first use
    std::unique_ptr<AudioTab> audio_;
    std::unique_ptr<TimelineTab> timeline_;
    std::unique_ptr<DirectionSection> direction_; // the camera's direction and spans (E-14)

    // the Effects section (E-14)
    edit::DocumentEditor documentEditor_;
    Parsed<edit::EffectsParsed> effectsParsed_;
    edit::EffectsParsed effects_;
    LineNote effectNote_;

    std::chrono::steady_clock::time_point now_{};
};

} // namespace avgen::ui::workspace
