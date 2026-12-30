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
    std::string id;    // "describe", "inspect", "render", "perform", "save", "check", "import"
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

// One of the creative direction's five boxes (ADR-3203), as project.get_state reports it.
struct DirectionRow {
    std::string key;    // "world", "mood", "look", "movement", "avoid": what project.write_creative_direction names
    std::string label;  // "World", "Mood and story", "Look", "Movement", "Avoid"
    std::string text;
    std::string status; // "Yours" | "Draft" | "Empty"
};

// ADR-3371: one thing the person has approved, as project.get_state lists it.
struct ApprovedRow {
    std::string id; // what project.withdraw_approval names
    std::string thing;
    std::string words;
};

struct OverviewModel {
    std::string title;           // the project's name
    std::string location;        // its file, ~ for home
    std::string saveState;       // "Saved" | "Unsaved changes" | "Saving..." | "Moved" | "Read-only"
    std::vector<std::string> facts;     // "154 nodes", "67 routes", "No music yet", ...
    std::vector<std::string> attention; // the degraded issues, then the project's own warnings
    std::vector<OverviewFix> attentionFix; // one per attention line
    // Files the project uses from outside its folder (owner, 2026-12-14), each with Import. Never a warning. Files under
    // the project folder are inside the project, whichever sub-folder holds them.
    std::vector<ElsewhereRow> elsewhere;
    // The creative direction: always five rows in this order, empty until the project's state is read.
    std::vector<DirectionRow> direction;
    std::vector<ApprovedRow> approved; // ADR-3371: in the order approved; empty: Overview shows no such section
    std::string resultsNote;     // what Latest results shows in this build
    std::vector<OverviewAction> next;
};

// The five boxes from project.get_state's "creativeDirection" (all five, in order, also when the state is not read yet).
[[nodiscard]] std::vector<DirectionRow> directionRows(const nlohmann::json& projectState);

// The entries of project.get_state's "approved", in its order. One without an id or a thing is left out.
[[nodiscard]] std::vector<ApprovedRow> approvedRows(const nlohmann::json& projectState);

[[nodiscard]] OverviewModel buildOverview(const AppState& state, const nlohmann::json& projectState,
                                          const std::filesystem::path& home, bool manualOnly);

} // namespace avgen::ui::studio
