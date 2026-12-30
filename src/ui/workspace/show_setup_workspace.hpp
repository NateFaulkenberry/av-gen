#pragma once

// The Show setup page (ADR-2426; plan Phase F, piece F-8): the development side of a show, drawn into `ws/setup`.
//
//   ┌ Show setup ────────────────────────────────────────────────────────────────────────────────┐
//   │ Devices     audio input, the inputs table, response, MIDI, OSC                               │
//   │ Outputs     output windows and the Syphon / NDI share.  Opening one starts a show            │
//   │ Projection  Start projection, display, size, scaling                                         │
//   │ Quality     live quality (profile, target, lowest rung), smoothing and anti-aliasing         │
//   │ Set list    the performer's projects in play order: up, down, remove, add; cold or missing   │
//   │                                                                          [ Go live... ]      │
//   └──────────────────────────────────────────────────────────────────────────────────────────────┘
//
// The sections are the legacy Live panel's, hosted in place through `ShowSetupHost` (one implementation of each, so the
// page and the panel cannot come to disagree); the page adds what the panel never said: which sections a running show
// closes, what opening an output does, the set list's order, and the way into Perform. `show_setup_logic.hpp` decides.

#include "ui/studio/set_list_view.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/show_setup_logic.hpp"
#include "ui/workspace/takes_logic.hpp"

#include <imgui.h>

#include <array>
#include <functional>
#include <string>

namespace avgen::ui::workspace {

struct ShowSetupHost {
    // The facts the decisions read, from the engine and the machine's live state.
    std::function<SetupFacts()> facts;
    // The legacy sections, drawn in place. Each draws its own controls and tooltips.
    std::function<void()> drawAudio;
    std::function<void()> drawMidi;
    std::function<void()> drawOsc;
    std::function<void()> drawOutputs;
    std::function<void()> drawProjectionButton; // Start or Stop, in the fixed top row
    std::function<void()> drawProjection;
    std::function<void()> drawQuality;
    std::function<void()> drawFeel;
    // The set list.
    std::function<studio::SetListView()> setList;
    std::function<void(std::size_t index, int delta)> moveEntry;
    std::function<void(std::size_t index)> removeEntry;
    std::function<void()> addOpenProject;
    std::function<void()> addFromFile; // a file dialog
    // The takes of the open project. Rename and Delete are a person's; each returns why it was refused, or nothing.
    std::function<TakesView()> takes;
    std::function<std::string(const std::string& name, const std::string& to)> renameTake;
    std::function<std::string(const std::string& name)> trashTake;
    std::function<std::string(const std::string& name)> playTake;
    std::function<void(const std::string& name)> renderTake; // opens Render with the take chosen
    // The Go-live gate (Perform's sheet).
    std::function<void()> goLive;
    // Brackets the hosted legacy sections: the host sets the panel's compact flag for the call.
    std::function<void(bool compact)> setCompact;
};

class ShowSetupWorkspace {
public:
    explicit ShowSetupWorkspace(studio::StudioStore& store) : store_(&store) {}
    ShowSetupHost host;

    void draw(ImGuiID dockspace);

private:
    static constexpr float kColumnWidth = 900.0f; // a readable column, left with a margin, not the whole window
    void section(const char* title, const SectionState& state);
    void drawSetList(const SectionState& state);
    void drawTakes();
    void drawGoLive(const SetupFacts& facts);

    studio::StudioStore* store_;
    std::string renaming_;            // the take whose name is being typed
    std::array<char, 80> newName_{};  // as typed
    bool focusName_ = false;
    std::string trashing_;            // the take the person is being asked about
    std::string takeProblem_;         // why the last Rename or Delete did not happen
};

} // namespace avgen::ui::workspace
