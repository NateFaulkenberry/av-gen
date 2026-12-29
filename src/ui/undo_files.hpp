#pragma once

// The files that Undo and Redo can bring back into the project (ADR-3385). The clean-up asks before it plans: a picture or
// a model that only an undo step still names must stay.

#include "ui/edit_history.hpp"

#include <string>
#include <vector>

namespace avgen::ui {

struct UndoFiles {
    std::vector<std::string> texts; // texts that name the files (documents as the project writes them, and plain names)
    // False: a step holds something whose files cannot be told from outside. Nothing may be removed while it does.
    bool whole = true;
};
[[nodiscard]] UndoFiles undoFiles(const EditHistory& history);

} // namespace avgen::ui
