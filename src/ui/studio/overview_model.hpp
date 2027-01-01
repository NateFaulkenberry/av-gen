#pragma once

// Overview's data (ADR-2275, ADR-3453): what the project is, its state, what needs attention and the next actions. Reads
// only: the application state, project.get_state (cached once per revision by the controller) and the newest results the
// host already has. ImGui-free.

#include "ui/studio/app_state.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace avgen::ui::studio {

struct OverviewAction {
    std::string id;    // "describe", "save", "check", "import"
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

// One thing that is wrong: what, where or what about it, and what puts it right.
struct AttentionRow {
    std::string text;  // as the engine says it, whole
    std::string title; // "A stem is missing"
    std::string under; // the path, or the rest of it
    OverviewFix fix;
    std::string allow; // ADR-3500: the kind its Allow button allows; empty: no such button
};

// What the project holds, one row each.
struct OverviewFact {
    std::string label; // "Scene", "Music", "Reactions", "Lights", "Timeline"
    std::string value; // "48 objects", "None"
    bool none = false;
};

// One of the project's newest results: a picture, and what it is.
struct OverviewResult {
    std::string job;     // the engine's id for it
    std::string name;
    std::string what;    // "Video, yesterday 21:14"
    std::string tooltip; // its file
    std::filesystem::path picture; // the file to show, empty: none can be
    std::string version;           // anything that changes when the picture does
};
struct OverviewResults {
    bool known = false; // false: they are still being looked for
    std::string error;
    std::size_t count = 0;
    std::vector<OverviewResult> latest; // newest first, no more than kLatestResults
};
inline constexpr std::size_t kLatestResults = 5;

// One file the project uses from outside its folder.
struct ElsewhereRow {
    std::string text;       // the file's name, or "and N more"
    std::string folder;     // where it is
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
    std::string title;    // the project's name
    std::string location; // the folder it is in, ~ for home
    std::string state;    // "unsaved changes", "saving...", "moved", "read-only"; empty when it is saved
    bool fresh = false;   // nothing in it yet
    bool saved = false;   // it has nothing to save
    std::vector<OverviewFact> facts;     // empty while the project is read
    std::vector<AttentionRow> attention; // what the asset report and the open said, then the project's own warnings
    // Files the project uses from outside its folder (owner, 2026-12-14), each with Import. Never a warning. Files under
    // the project folder are inside the project, whichever sub-folder holds them.
    std::vector<ElsewhereRow> elsewhere;
    std::size_t outside = 0; // how many there are, listed or not
    // The creative direction: always five rows in this order, empty until the project's state is read.
    std::vector<DirectionRow> direction;
    std::vector<ApprovedRow> approved; // ADR-3371: in the order approved; empty: Overview shows no such section
    std::vector<OverviewAction> next;
};

// The five boxes from project.get_state's "creativeDirection" (all five, in order, also when the state is not read yet).
[[nodiscard]] std::vector<DirectionRow> directionRows(const nlohmann::json& projectState);

// The entries of project.get_state's "approved", in its order. One without an id or a thing is left out.
[[nodiscard]] std::vector<ApprovedRow> approvedRows(const nlohmann::json& projectState);

[[nodiscard]] OverviewModel buildOverview(const AppState& state, const nlohmann::json& projectState,
                                          const std::filesystem::path& home, bool manualOnly);

} // namespace avgen::ui::studio
