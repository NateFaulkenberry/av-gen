#pragma once

// The one-writer guard, Studio's side (Phase C1; plan section 5.2 rule W1, orchestrator decision O2).
//
// While an agent task can change the project, the person's own edits are refused: "Claude is working. Stop to edit."
// A lock is the only choice that cannot lose work silently (the plan's reason). It stands in for the engine's write
// lease (U-1), which Phase F enforces for every session; until then Studio enforces it for the one session it owns.
//
// The decision is pure. `decide` says, for each source of an edit, whether it may proceed given the agents slice, and
// the places that write (the edit system, the Session client, the legacy panels, the gizmo) ask the same function, so
// no editor can disagree with another. Reading, navigating, selecting, scrubbing the timeline and changing the view
// are never refused; neither are Save and Stop.
//
// Who holds the writer comes from `AgentTask::holdsWriter` (a value the control plane's projection sets), never from
// the state's words. A task that is Paused or Held still has its transaction open, so it still holds it; a task that
// proposed a plan and waits for the person has changed nothing, so it does not.

#include "ui/studio/store.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace avgen::ui::studio {

// Where an edit came from. The first block writes the project; the second never does.
enum class EditSource : std::uint8_t {
    Slider,          // a parameter widget (legacy panels, Parameters)
    InspectorField,  // an inspector writer
    Gizmo,           // a viewport drag, placement or brush stroke
    UndoRedo,        // Undo, Redo, and a jump in the history
    EditCommand,     // Cut, Paste, Duplicate, Delete
    Timeline,        // a key, cue, shot or clip edit
    SessionCall,     // a mutating tool Studio's operator session calls
    // ---- never refused ----
    Read,
    Navigate,        // open a workspace, a panel, a result
    Select,
    Scrub,           // move the playhead, play, pause
    View,            // viewport view, zoom, layout
    Save,
    Stop,
};

[[nodiscard]] std::string_view editSourceName(EditSource source);
// True for the sources that write the project.
[[nodiscard]] bool isWrite(EditSource source);

struct GuardDecision {
    bool allowed = true;
    std::string reason; // why not ("Claude is working. Stop to edit."); empty when allowed
    [[nodiscard]] explicit operator bool() const { return allowed; }
};

// The one decision. Allowed unless the source writes and some task holds the writer.
[[nodiscard]] GuardDecision decide(EditSource source, const AgentsSlice& agents);

// The refusal text for the writer now, empty when nobody holds it. The edit system and the Session client take this
// as their gate.
[[nodiscard]] std::string writerRefusal(const AgentsSlice& agents);

// The banner across the workspace while a task holds the writer; empty when none does.
[[nodiscard]] std::string writerBannerText(const AgentsSlice& agents);

} // namespace avgen::ui::studio
