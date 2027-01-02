#pragma once

// ADR-2208 (contract 4.1 §2, §4): the project's asset root as a session reports it. The project FOLDER is the
// containment and grant root; `assets/` under it is the asset store; the project and scene files are documents.
// `session.info.project` and `project.get_state` both report this object.

#include "api/path_policy.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace avgen::app {
class Engine;
}

namespace avgen::api {

// Each list in the report is capped; its count is the total (project.validate lists them all).
inline constexpr std::size_t kAssetListCap = 50;

// {assetRoot, projectFolder, assetRootState: ok | missing | unwritable, degraded, unresolvedCount, unresolved[]
// {pointer, path, kind, reason: missing | undecodable | refused, message}}. Nulls and "none" with no project open.
// degraded: unresolvedCount > 0 or assetRootState unwritable. A missing folder is no fault by itself.
[[nodiscard]] nlohmann::json assetRootReport(const app::Engine& engine, const PathPolicy& paths);

// ADR-2208 §3: where a file a reference resolved to sits, and how the report names it.
enum class ReferenceScope : std::uint8_t { Project, ProjectUnmanaged, External, Builtin };
[[nodiscard]] const char* referenceScopeName(ReferenceScope scope); // project, project-unmanaged, external, builtin
struct ClassifiedReference {
    ReferenceScope scope = ReferenceScope::External;
    std::string path; // relative to assets/ (project), to the project folder (project-unmanaged), absolute (external)
};
// Canonicalises both sides (one realpath of the file's parent), so a symlinked worktree or /var vs /private/var does
// not move a file between scopes. `written` starting "builtin:" is Builtin, whatever the file.
[[nodiscard]] ClassifiedReference classifyReference(const std::filesystem::path& projectFolder,
                                                    const std::filesystem::path& file, std::string_view written = {});

// The output schema fragment for the report, for the tools that carry it.
[[nodiscard]] nlohmann::json assetRootReportSchema();

} // namespace avgen::api
