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
// whole block in its outcome (U-8) and the journal copies it, no outcome carries `affected` and the card shows the
// flat list of parameter paths it has today.
//
// ImGui-free: tests/unit/test_change_set_logic.cpp.

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace avgen::ui::workspace {

struct ChangeRow {
    std::string label;  // "Glow", "audio.bass -> scene/volumeDensity", "models/heart.glb"
    std::string detail; // "added", "9 values", "overwritten"
    bool warning = false; // an overwritten file
};

struct ChangeGroup {
    std::string name;    // "Scene", "Look", "Reactivity", "Files", "Renders"
    std::string summary; // "+2 nodes", "19 values", "+1 route", "2 files", "1 job"
    std::vector<ChangeRow> rows;
};

// Only groups with something in them, in the order above. Tolerant: a missing or malformed member is an empty one.
[[nodiscard]] std::vector<ChangeGroup> groupAffected(const nlohmann::json& affected);

} // namespace avgen::ui::workspace
