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

// project.changes's answer (ADR-3101): the changes a person would want named first (nodes and routes added or removed,
// the timeline, presets or sequence, then parameter values; the kinds take turns so each is named), one page of them, and `counts` by kind for all of them.
// `args`: `kind` and `target` (a prefix) filter; `limit` (default 40, at most 500) and `offset` page; a page also stops
// at about 16,000 characters. Each change is {kind, target, text}, with `before` and `after` when they are short
// (a number, a yes/no, a short string or up to four numbers) or when `detail` is set.
[[nodiscard]] nlohmann::json compactChanges(const nlohmann::json& changes, const nlohmann::json& args);

// A parameter value as a short reading: 0.314159 -> "0.3142", [1, 2, 3] -> "[1, 2, 3]", a string quoted.
[[nodiscard]] std::string shortValue(const nlohmann::json& value);

} // namespace avgen::ai
