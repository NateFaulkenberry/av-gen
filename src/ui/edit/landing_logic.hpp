#pragma once

// Where a pointer the table routes to Edit (or Render) actually lands, ImGui-free (ADR-2462; plan Phase E, E-14).
//
// The pointer table (`editorFor`) names an editor and a section. A section that is named but draws no row for the
// pointer is a dead end a person can reach from a Problems row: the jump opens, and the value is not there. This is the
// one table of what each section draws, kept beside the logic the drawing takes its rows from (direction_logic,
// effects_logic, render_edit_logic), and `landingFor` answers whether a pointer has a drawn row. A test sweeps every rule
// of the pointer table through it.

#include "ui/edit/pointer_editor.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::edit {

// The document pointers the section draws rows for, as "<document>:<pointer prefix>".
[[nodiscard]] std::vector<std::string> surfaceOf(Workspace workspace, Section section);

struct Landing {
    bool drawn = false;
    std::string row; // the surface entry that holds it
};
// `document` and `pointer` are what was given to `editorFor`.
[[nodiscard]] Landing landingFor(const EditorTarget& target, std::string_view document, std::string_view pointer);

} // namespace avgen::ui::edit
