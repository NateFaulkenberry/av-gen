#pragma once

// Where Go to and the Edit hand-offs land (ADR-2460; plan Phase E, E-10 and E-13). The pointer table (`editorFor`) says
// which editor owns a pointer; this says what opening that editor DOES in the Edit workspace, and which editor Inspect's
// Edit button opens for what Inspect is showing. Both are pure and tested, so the Problems tab's Go to, Create's change
// rows and Inspect's Edit button agree.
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
        ShowTab,          // bring Edit's bottom tab `tab` (Modulation, Timeline or Audio) forward
        OpenWorkspace,    // the editor is in another workspace
    };
    Kind kind = Kind::None;
    std::string name;
    Section tab = Section::None;
    Workspace workspace = Workspace::Edit;
    std::string note; // shown beside the button: a refusal, or where the fix is
};
[[nodiscard]] GoToPlan planGoTo(const EditorTarget& target);

// Inspect's Edit button for what the inspector shows now: enabled with the editor to open, or disabled with the reason.
struct Handoff {
    bool enabled = false;
    std::string why;     // the disabled button's reason
    EditorTarget target; // the editor: the same selection, the section that owns it
};
[[nodiscard]] Handoff editHandoff(const studio::InspectedSubject& subject);

} // namespace avgen::ui::edit
