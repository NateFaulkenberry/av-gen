#pragma once

// ADR-2771: what a request changed that STAYS in the project, as short lines a person (and the model that made them)
// can read: "camera/orbitSpeed 0 -> 0.314". Built from a transaction's `affected` block, which is measured from the
// engine (the document before against the document now), never from what the model or a tool says it did -- so the
// reply cannot omit a change by not mentioning it.
//
// What counts: parameter base values that differ, routes and nodes added, removed or changed, and the timeline,
// presets or sequence when they differ. Not what is written beside the project (a render's output files, job ids):
// those are results, not state the project now carries.

#include <nlohmann/json.hpp>

#include <cstddef>
#include <string>

namespace avgen::ai {

// A list of {kind: parameter | route | node | timeline | presets | sequence, target, before?, after?, text}.
[[nodiscard]] nlohmann::json persistentChanges(const nlohmann::json& affected);

// The line the reply is closed with: "What stays in the project ...", up to `cap` bullets then "and N more". Empty for
// an empty list.
[[nodiscard]] std::string persistentChangesFooter(const nlohmann::json& changes, std::size_t cap = 12);

// A parameter value as a short reading: 0.314159 -> "0.3142", [1, 2, 3] -> "[1, 2, 3]", a string quoted.
[[nodiscard]] std::string shortValue(const nlohmann::json& value);

} // namespace avgen::ai
