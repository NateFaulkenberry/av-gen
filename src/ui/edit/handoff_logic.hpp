#pragma once

// Where Go to lands (ADR-2460; plan Phase E, E-10 and E-13, now in Inspect). The pointer table (`editorFor`) says which
// editor owns a pointer; this says what opening that editor DOES in Inspect. It is pure and tested, so the Problems
// tab's Go to and Create's change rows agree.
//
// ImGui-free: tests/unit/test_ui_edit_handoff.cpp.

#include "ui/edit/pointer_editor.hpp"
#include "ui/studio/store.hpp"

#include <string>

namespace avgen::ui::edit {

// What opening an `EditorTarget` does.
struct GoToPlan {
    enum class Kind : std::uint8_t {
        None,             // nothing opens; `note` says why
        SelectNode,       // select the node `name` (the inspector follows the one selection)
        SelectLight,      // select the light `name`
        SelectEnvironment,
        SelectCamera,
        FocusParameter,   // show the parameter path `name` first in the inspector
        ShowTab,          // bring Inspect's bottom tab `tab` (Timeline, or Audio: the Stems tab) forward
        OpenModulation,   // Advanced's Modulation panel, on the route `name` (an index, or empty: the top)
        OpenWorkspace,    // the editor is in another workspace
    };
    Kind kind = Kind::None;
    std::string name;
    Section tab = Section::None;
    Workspace workspace = Workspace::Inspect;
    std::string note; // shown beside the button: a refusal, or where the fix is
};
[[nodiscard]] GoToPlan planGoTo(const EditorTarget& target);

} // namespace avgen::ui::edit
