#pragma once

// The Create workspace (ADR-2278; plan section 5.2, A2 report section 4.2): the agent workspace's frame, drawn into
// the `ws/create` dock tree the shell keeps alive.
//
//   ┌ ITERATIONS ─┬─ RESULTS (Phase C1: the result viewer) ─┬─ ITERATION #3 ─────────────┐
//   │ #3 ● working│                                          │ request, state, summary     │
//   │ #2 ✓        │                                          │ What changed: 4 values      │
//   │ #1 ✗ rolled │                                          │ [Undo iteration] [Stop]     │
//   │    back     │                                          │ ▸ Steps (the transcript)    │
//   ├─────────────┴──────────────────────────────────────────┴─────────────────────────────┤
//   │ Describe a change...                                                [Send ⌘↵] [Stop] │
//   └───────────────────────────────────────────────────────────────────────────────────────┘
//
// Every engine fact comes from the control plane's task and its outcome; nothing here calls the engine. Send, Stop
// and Undo iteration are commands in the registry (`create.*`), so the buttons, the palette and Cmd+Enter answer the
// same way. Undo iteration runs the registry's Edit > Undo: it is one Cmd+Z, offered only while the iteration is the
// newest edit (`taskUndoState`).
//
// `update` runs every frame, whichever workspace is showing: it keeps the journal and the store's `agents`
// projection current, and resets the workspace when the project generation moves (the rail, the selection, the
// composer, and the control plane's finished history, which used never to be cleared).

#include "ui/shell/commands.hpp"
#include "ui/workspace/create_logic.hpp"

#include <imgui.h>

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace avgen::ai {
class ControlPlane;
} // namespace avgen::ai

namespace avgen::app {
class EditSystem;
} // namespace avgen::app

namespace avgen::ui::workspace {

class CreateWorkspace {
public:
    // Installed once by the host; all outlive the workspace.
    ai::ControlPlane* plane = nullptr; // null: this build or session has no assistant
    app::EditSystem* edits = nullptr;
    studio::StudioStore* store = nullptr;
    shell::CommandRegistry* commands = nullptr;
    std::function<shell::GateContext()> gates; // the shell's gate context, now
    std::function<void()> openSettings;        // Settings, on the AI section

    explicit CreateWorkspace(std::string runToken) : model_(std::move(runToken)) {}

    // Adds the `create.*` commands. Call once, after the shell's own table.
    void registerCommands();
    // Every frame, whichever workspace shows (`CreateModel::update`).
    void update();
    // The workspace body, into the shell's `ws/create` dock node.
    void draw(ImGuiID dockspace, bool rebuildLayout);

    // ADR-2367: "Ask the art agent" from Inspect. Puts `reference` (what is being asked about: a node, its asset id,
    // the authoring source) at the head of the composer's draft and focuses it; the person writes the request and
    // sends it. Nothing is sent from here.
    void compose(const std::string& reference);

    // Actions (the commands run these).
    void send();
    void stop();
    void undoIteration();

    [[nodiscard]] const CreateModel& model() const { return model_; }

private:
    [[nodiscard]] ComposerFacts composerFacts() const { return model_.composerFacts(draft_[0] != '\0'); }
    [[nodiscard]] const Iteration* selected() const;
    void buildLayout(ImGuiID dockspace);

    void drawRail();
    void drawResults();
    void drawCard();
    void drawComposer();
    void drawNotConfigured(bool compact);
    void drawSteps(const Iteration& it);

    CreateModel model_;
    std::uint64_t seenResets_ = 0;
    // Panel-local state, cleared on a project reset.
    std::string selectedId_; // empty: follow the newest
    std::string draft_ = std::string(4096, '\0');
    bool focusComposer_ = false;
    bool stepsOpen_ = false;
    std::string status_;
};

} // namespace avgen::ui::workspace
