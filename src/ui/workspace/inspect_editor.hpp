#pragma once

// The editing half of the Inspect workspace (ADR-2410 and the sections after it, folded into Inspect by ADR-2940): the
// editable inspector (sections, the tree of every value and its search, Add key, MIDI Learn, the badges), the Problems and
// History tabs, the Timeline tab and the Stems tab's audio controls. Inspect draws the frame (its outline, viewport and
// docked windows) and calls these into its own windows; this class owns what they read and write.
//
//   Inspector  search · name · kind · About · the selection's sections · All values, one tree in place (ADR-3443)
//   Stems      main track · meters · per-stem gain, offset, role · feeds · tempo
//   Problems   Validate and the findings, each with a Go to       History   every change, click to go back
//   Timeline   shots, markers and keys
//
// It holds the one row reader and the one row gesture the property rows share (ui/kit/row_session.hpp). Every write is a
// Session call: a drag is one `GestureTransaction` (one history entry), a seek is `sequencer.set_playhead`, a jump in
// History is the edit system's.

#include "app/edit_system.hpp"
#include "ui/edit/document_edit.hpp"
#include "ui/workspace/transport_strip.hpp"
#include "ui/edit/effects_logic.hpp"
#include "ui/edit/handoff_logic.hpp"
#include "ui/edit/history_model.hpp"
#include "ui/edit/inspector_sections.hpp"
#include "ui/edit/param_index.hpp"
#include "ui/edit/problems_model.hpp"
#include "ui/edit/transport_logic.hpp"
#include "ui/editor_layout.hpp"
#include "ui/inspect/inspect_workspace.hpp"
#include "ui/kit/property_row.hpp"
#include "ui/kit/row_session.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/edit_tab_env.hpp"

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

// What the editor needs from Studio. All Studio-owned; none of it is a Session call.
struct EditHost {
    // Studio's own transport (the playhead a key is added at, the length the Timeline tab draws).
    std::function<edit::TransportFacts()> transport;
    // The row menu and the history.
    std::function<void(const std::string& text)> copy;
    std::function<void(const std::string& parameterPath)> midiLearn;
    std::function<bool()> midiAvailable;
    // What MIDI moves, by parameter path ("Launchkey, CC 21"): a row's MIDI badge. And where a click on it goes.
    std::function<std::map<std::string, std::string>()> midiTargets;
    std::function<void(const std::string& parameterPath)> openMidi;
    std::function<std::size_t(std::size_t depth)> jumpTo; // EditSystem::jumpTo
    // The native file dialog for an audio file; the answer (empty: cancelled) comes on a later frame (E-7).
    std::function<void(std::function<void(std::string)>)> pickAudioFile;
    std::function<ContactSoundFacts()> contactSounds; // ADR-3241
    // Where Inspect cannot write yet: the Advanced workspace.
    std::function<void()> openAdvanced;
    // A row's route badge: Advanced > Modulation > Routes, on the route named by `source` and `target` (either may be
    // empty: the routes tab opens at the top).
    std::function<void(const std::string& source, const std::string& target)> openModulation;
    // G-9: Re-cut (the director cuts the film again from its saved settings), and whether it can right now.
    std::function<void()> recutDirector;
    std::function<session::Gate()> recutGate;
    // Go to for an editor in another workspace (Render, Advanced): switches to it.
    std::function<void(edit::Workspace)> openWorkspace;
};

class InspectEditor final : public inspect::EditorSurface {
public:
    InspectEditor(session::SessionClient& client, studio::StudioStore& store, inspect::InspectWorkspace& inspect);
    ~InspectEditor() override;

    EditHost host;
    // The one undo history and its saved marker (the person's and the assistant's edits share it).
    app::EditSystem* edits = nullptr;

    // Every frame, whichever workspace shows: reads for what is visible, a project change forgets the last project's.
    void update(std::chrono::steady_clock::time_point now);

    // inspect::EditorSurface: what Inspect's windows call into.
    void beginFrame() override;
    void endFrame() override;
    void drawInspector(const std::function<void()>& about, const std::function<void()>& after) override;
    void drawStems() override;
    void drawProblems() override;
    void drawHistory() override;
    void drawTimeline() override;

    // Brings one of the Timeline tab's lists to the front ("shots", "markers", "keys"): a capture asks.
    void showTimelineList(const std::string& name);
    // The `document.patch` findings (an applied or dry-run patch): shown in Problems until the next Validate.
    void notePatchFindings(const nlohmann::json& findings) { (void)problems_.setPatch(findings); }
    // Runs Validate now (the button's call). False when its gate refuses it. The one place `project.validate` is
    // called: when it becomes a cancellable job, only `validate` and its completion change.
    bool validate();
    // Opens the editor `target` names, through the pointer table's answer: selects what it names in the one selection,
    // brings the bottom tab forward, or asks Studio for the other workspace. Returns the note to show ("" when it
    // opened). The caller shows Inspect.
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
    // What the light actions last said ("Added Point Light.", or why not), for the gate log and a test.
    [[nodiscard]] const std::string& lightNote() const { return lightNote_; }
    [[nodiscard]] std::size_t historyRows() const { return history_.rows.size(); }

private:
    // The inspector (inspect_editor_inspector.cpp; ADR-2422, E-3).
    void drawSubject(const edit::Owner& subject, const std::function<void()>& about, const std::function<void()>& after,
                     kit::PropertyRowEnv& env);
    void drawInspectorHeader(const edit::Owner& subject);
    void drawSearchBox();
    // The tree of values (inspect_editor_tree.cpp; ADR-3443).
    void drawAllValues(kit::PropertyRowEnv& env, int depth);
    [[nodiscard]] static float rowX(int depth); // where a row's label starts, from the panel's left edge
    void drawLines(std::vector<edit::TreeLine>& lines, kit::PropertyRowEnv& env);
    void drawHeadingLine(const edit::TreeLine& line, kit::PropertyRowEnv& env);
    void drawSection(const edit::InspectorSection& section, const std::string& key, kit::PropertyRowEnv& env, bool openByDefault = true);
    bool drawHeading(const std::string& title, const std::string& key, std::size_t count, kit::PropertyRowEnv& env, bool openByDefault);
    [[nodiscard]] bool openNow(const std::string& key, bool byDefault) const;
    [[nodiscard]] std::pair<int, bool> cameraUse() const;
    [[nodiscard]] std::string lightNamed(const std::string& id) const;
    void selectOwner(const edit::Owner& owner);
    void dropUnregistered(edit::InspectorSection& section) const;
    void readMidi();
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
    void drawEffect(const edit::EffectEntry& entry, kit::PropertyRowEnv& env, const session::Gate& gate);
    void drawEffectTextRows(const world::EffectInstance& effect, kit::PropertyRowEnv& env, const session::Gate& gate);
    void applyEffectPatch(const edit::EffectPatch& patch);
    void drawLightActions(const edit::Owner& subject);
    void serviceLightOp();
    void startLightOp(int kind, const std::string& name, const std::string& arg);
    void setOnce(const std::string& path, float value, const std::string& label);
    [[nodiscard]] edit::Owner inspectedOwner() const;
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
    edit::ParamIndex index_;      // every value's name, as a tree
    char searchBuf_[128] = {};
    bool searching_ = false;
    std::string lookingAt_; // the subject or the search the panel last showed
    std::map<std::string, bool> searchOpen_; // headings opened or closed during this search
    std::uint64_t searchOpenRevision_ = 0;
    // "All values" as last arranged, and what for: arranged again only when one of these moves.
    struct AllValues {
        std::uint64_t serial = 0;
        std::uint64_t opened = 0;
        std::string search;
        int mode = 0;
        bool explicitFov = false;
        int depth = 0;
        float width = 0.0f;
        friend bool operator==(const AllValues&, const AllValues&) = default;
    } allFor_;
    edit::TreeLines all_;
    std::map<std::string, float> heights_; // the lines taller than a row (a warning under one), by path or key
    float heightsWidth_ = 0.0f;
    std::map<std::string, std::string> midiTargets_;
    std::chrono::steady_clock::time_point midiReadAt_{};
    std::vector<std::string> extraPolls_; // read but not drawn (the camera's mode)
    // A light's add, remove, rename or duplicate (document.patch, one undo entry each)
    struct LightOp {
        int kind = 0; // 0 none, 1 remove, 2 rename, 3 duplicate, 4 add
        std::string name;
        std::string arg;
        std::string type;       // add: the kind of light
        float position[3] = {}; // add: where, and aimed along `direction`
        float direction[3] = {};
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
    std::uint64_t generation_ = 0;

    // routes (modulation.list)
    const nlohmann::json* routesFrom_ = nullptr;
    std::optional<session::RevisionKey> routesKey_;
    // the open project's warnings (project.get_state)
    const nlohmann::json* warningsFrom_ = nullptr;
    std::uint64_t warningsGeneration_ = 0;

    // The first route into each target (modulation.list): what a row's route badge opens in Advanced's Modulation panel.
    std::map<std::string, std::string, std::less<>> routeSourceOf_;

    // history
    edit::HistoryView history_;
    std::uint64_t historyRevision_ = ~std::uint64_t{0};
    std::optional<std::uint64_t> historySaved_;
    std::string historyNote_;

    // problems
    session::CallHandle validateCall_;
    std::string goToNote_;

    session::CallHandle keyCall_;
    LineNote rowNote_; // a key that could not be added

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
