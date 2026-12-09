#pragma once

// [NEEDS API LEVEL 3] "What changed", grouped (ADR-2281; plan section 5.2, A2 report section 4.5).
//
// A transaction's `affected` block (API level 3, ADR-2174 on eng/engine-api-api3) as the rows the task card shows:
//   Scene       nodes added, removed and changed, by name
//   Look        parameters, grouped under the node (`nodes/<name>/...`) or the domain (`scene/...`) they belong to
//   Reactivity  routes, "source -> target"
//   Files       created, replaced, overwritten (a warning) and deleted
//   Renders     the transaction's jobs
// The UI groups the rows; it computes no diff. Every name and count is the engine's. Until the control plane keeps the
// whole block (U-8, landed with C1) the outcome and the journal carry it; an iteration recorded before that shows the
// flat list of parameter paths. Scene and Look rows name the node a click selects in Inspect.
//
// ImGui-free: tests/unit/test_change_set_logic.cpp.

#include <nlohmann/json.hpp>

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::workspace {

struct ChangeRow {
    std::string label;  // "Glow", "audio.bass -> scene/volumeDensity", "models/heart.glb"
    std::string detail; // "added", "9 values", "overwritten"
    bool warning = false; // an overwritten file
    // C1: the scene node this row stands for, when a click can select it in Inspect (a Scene row that was added or
    // changed; a Look row under `nodes/<name>/...`). Empty for everything else, and for a node the change removed.
    std::string node;
    // Set by `resolveNodes`: the node is no longer in the scene (removed by this change or since). Reads as removed,
    // and never selects.
    bool gone = false;
};

struct ChangeGroup {
    std::string name;    // "Scene", "Look", "Reactivity", "Files", "Renders"
    std::string summary; // "+2 nodes", "19 values", "+1 route", "2 files", "1 job"
    std::vector<ChangeRow> rows;
};

// Only groups with something in them, in the order above. Tolerant: a missing or malformed member is an empty one.
[[nodiscard]] std::vector<ChangeGroup> groupAffected(const nlohmann::json& affected);

// C1 (ADR-2281): marks the rows whose node `exists` denies as gone, so the card shows them as removed and a click does
// nothing. `exists` is the host's question of the live scene; the UI keeps no copy of it.
void resolveNodes(std::vector<ChangeGroup>& groups, const std::function<bool(const std::string&)>& exists);

// Whether a click on `row` selects its node in Inspect.
[[nodiscard]] inline bool selectable(const ChangeRow& row) { return !row.node.empty() && !row.gone; }

// E-13 (ADR-2460): the document and JSON pointer a change row stands for, so Create opens its editor through the one
// pointer table (`edit::editorFor`) rather than a table of its own. A node row is `/nodes/<index>` of the scene (the
// index in the scene's node list, from `nodeIndex`), a Look row under "scene", "lights" or "camera" the scene's own
// section, a Reactivity row the project's `/routes`. Empty `pointer` for a row no editor owns (a file, a render, a node
// that is gone or not in the list).
struct RowPointer {
    std::string document; // "scene" or "project"
    std::string pointer;
    [[nodiscard]] bool empty() const { return pointer.empty(); }
};
[[nodiscard]] RowPointer rowPointer(const ChangeGroup& group, const ChangeRow& row,
                                    const std::function<std::optional<std::size_t>(const std::string&)>& nodeIndex);

} // namespace avgen::ui::workspace
