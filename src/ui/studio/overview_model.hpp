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

struct OverviewModel {
    std::string title;           // the project's name
    std::string location;        // its file, ~ for home
    std::string saveState;       // "Saved" | "Unsaved changes" | "Saving..." | "Read-only"
    std::vector<std::string> facts;     // "154 nodes", "67 routes", "No music yet", ...
    std::vector<std::string> attention; // the degraded issues, then the project's own warnings
    // Information only, never a warning (ADR-2208): working files outside the project's assets/ folder, each line
    // "Outside this project: <path>" or "In the project folder, not in assets/: <path>", then "and N more".
    std::vector<std::string> elsewhere;
    std::string resultsNote;     // what Latest results shows in this build
    std::vector<OverviewAction> next;
};

[[nodiscard]] OverviewModel buildOverview(const AppState& state, const nlohmann::json& projectState,
                                          const std::filesystem::path& home, bool manualOnly);

} // namespace avgen::ui::studio
