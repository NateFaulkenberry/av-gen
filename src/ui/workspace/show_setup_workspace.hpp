#pragma once

// The Show setup page (ADR-2426, ADR-3453): the development side of a show, drawn into `ws/setup`.
//
//   Show setup   4 projects in the set list                        [Start projection] [Go live...]
//   +- Sound in --------+  +- MIDI in ---------+  +- Projection ------+  +- Set list --------+
//   +-------------------+  +- Tempo -----------+  +- More outputs ----+  +- Takes -----------+
//                          +- OSC -------------+  +- Share ...        +
//
// Cards in as many columns as there is room for. The cards of the devices, the outputs and the quality are the
// ControlPanel's, drawn through `ShowSetupHost`; the set list and the takes are this page's. Which of them a running show
// locks is `show_setup_logic.hpp`'s.

#include "ui/studio/set_list_view.hpp"
#include "ui/workspace/show_setup_logic.hpp"
#include "ui/workspace/takes_list.hpp"

#include <imgui.h>

#include <functional>
#include <string>

namespace avgen::ui::workspace {

struct ShowSetupHost : TakesHost {
    // The facts the decisions read, from the engine and the machine's live state.
    std::function<SetupFacts()> facts;
    // Called once a frame before the cards: the devices looked for again now and then.
    std::function<void()> refresh;
    // One card each, or more. `locked`: shown, and nothing in it can be changed.
    using DrawCards = std::function<void(bool locked)>;
    DrawCards drawSound;
    DrawCards drawControl; // MIDI, the tempo, OSC
    DrawCards drawProjection;
    DrawCards drawOutputs; // more outputs, and the shared picture
    DrawCards drawQuality;
    // The projection, started and stopped from the page's bar.
    std::function<bool()> projecting;
    std::function<void()> startProjection;
    std::function<void()> stopProjection;
    // The set list.
    std::function<studio::SetListView()> setList;
    std::function<void(std::size_t index, int delta)> moveEntry;
    std::function<void(std::size_t index)> removeEntry;
    std::function<void()> addOpenProject;
    std::function<void()> addFromFile; // a file dialog
    // The Go-live gate (Perform's sheet).
    std::function<void()> goLive;
};

class ShowSetupWorkspace {
public:
    ShowSetupHost host;

    void draw(ImGuiID dockspace);

private:
    void drawBar(const SetupFacts& facts);
    void drawSetList(bool locked);
    void drawTakes();

    TakesList takes_;
};

} // namespace avgen::ui::workspace
