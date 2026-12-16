#pragma once

// Overview's data (ADR-2275; plan section 3, A1 section 4.5): what the project is, its state, what needs attention and
// the next actions. Reads only: the application state, project.get_state (cached once per revision by the
// controller) and nothing else. ImGui-free.
//
// Latest results need API level 3 (output.list); until then the section says so rather than showing anything made up.

#include "ui/studio/app_state.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace avgen::ui::studio {

struct OverviewAction {
    std::string id;    // "describe", "inspect", "edit", "render", "perform", "save", "check", "import"
    std::string label;
    bool enabled = true;
    std::string reason; // why not, when disabled
};

// A repair AV Gen offers for one warning (project.list_fixes): the button's id and label and what it does.
struct OverviewFix {
    std::string id;     // empty: no repair for this line
    std::string label;
    std::string detail; // the tooltip
};

// One file the project uses from outside its folder.
struct ElsewhereRow {
    std::string text;       // the path
    std::string path;       // what Import sends; empty for the "and N more" line
    bool importable = false;
};

struct OverviewModel {
    std::string title;           // the project's name
    std::string location;        // its file, ~ for home
    std::string saveState;       // "Saved" | "Unsaved changes" | "Saving..." | "Read-only"
    std::vector<std::string> facts;     // "154 nodes", "67 routes", "No music yet", ...
    std::vector<std::string> attention; // the degraded issues, then the project's own warnings
    std::vector<OverviewFix> attentionFix; // one per attention line
    // Files the project uses from outside its folder (owner, 2026-12-14), each with Import. Never a warning. Files under
    // the project folder are inside the project, whichever sub-folder holds them.
    std::vector<ElsewhereRow> elsewhere;
    std::string resultsNote;     // what Latest results shows in this build
    std::vector<OverviewAction> next;
};

[[nodiscard]] OverviewModel buildOverview(const AppState& state, const nlohmann::json& projectState,
                                          const std::filesystem::path& home, bool manualOnly);

} // namespace avgen::ui::studio
