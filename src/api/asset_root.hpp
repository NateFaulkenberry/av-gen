#pragma once

// ADR-2208 (contract 4.1 §2, §4): the project's asset root as a session reports it. The project FOLDER is the
// containment and grant root; `assets/` under it is the asset store; the project and scene files are documents.
// `session.info.project` and `project.get_state` both report this object.

#include "api/path_policy.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>

namespace avgen::app {
class Engine;
}

namespace avgen::api {

// Each list in the report is capped; its count is the total (project.validate lists them all).
inline constexpr std::size_t kAssetListCap = 50;

// {assetRoot, projectFolder, assetRootState: ok | missing | unwritable, degraded, unresolvedCount, unresolved[]
// {pointer, path, kind, reason: missing | undecodable | refused, message}}. Nulls and "none" with no project open.
// degraded: unresolvedCount > 0 or assetRootState != ok.
[[nodiscard]] nlohmann::json assetRootReport(const app::Engine& engine, const PathPolicy& paths);

// The output schema fragment for the report, for the tools that carry it.
[[nodiscard]] nlohmann::json assetRootReportSchema();

} // namespace avgen::api
