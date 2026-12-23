#pragma once

// The environment of every Claude Code child Studio starts (ADR-2298): one implementation of the "always scrubbed,
// always given its own folder" rule, shared by the accounts model (app/claude_accounts) and the assistant's session
// (U-20's claude_session). ImGui-free and window-free.
//
//   * Every child gets CLAUDE_CONFIG_DIR, set explicitly to an absolute folder. An inherited one is never passed on, so
//     the Mac's default login (~/.claude and its Keychain entry) is never read or written.
//   * The variables that outrank a stored login are removed, so the folder's own sign-in is the only credential, and
//     Studio never passes one through the environment.
//   * Every CLAUDE_CODE_* variable and the relay's AVGEN_ATTACH_TICKET are removed.
//   * The nested-session markers are removed, so a Studio started from inside Claude Code does not start children
//     that think they are nested.

#include "core/error.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::ai::claude_env {

// The names removed from every child's environment, CLAUDE_CONFIG_DIR first (it is replaced, never inherited), and
// AVGEN_ATTACH_TICKET (the U-17 relay's ticket). Every name starting with `kScrubbedPrefix` is removed too; the ones
// listed here are listed for readability.
inline constexpr std::string_view kScrubbedPrefix = "CLAUDE_CODE_";
[[nodiscard]] const std::vector<std::string>& scrubbedVariables();
// True for a listed name or any CLAUDE_CODE_* name (exact names; a lookalike such as CLAUDECODE_X is not matched
// unless it is listed).
[[nodiscard]] bool isScrubbed(std::string_view name);

// `baseEnv` is the parent's environment ("NAME=value"). The result is complete: every entry not in
// `scrubbedVariables()`, then CLAUDE_CONFIG_DIR=`configDir`. Refuses an empty or relative folder: no child ever starts
// without one.
[[nodiscard]] Result<std::vector<std::string>> accountEnvironment(const std::filesystem::path& configDir,
                                                                  const std::vector<std::string>& baseEnv);

// U-20 (ADR-2322), the assistant's session: as above, plus CLAUDE_CODE_PROJECT_DIR_NAME=`projectDirName` (one path
// component, refused otherwise) and `extra` variables after the scrub, each replacing an inherited one; an extra with
// a scrubbed name is dropped, never passed. Also CLAUDE_CODE_MCP_TOOL_IDLE_TIMEOUT=0 (U-4: a held tool call must not
// be aborted for being quiet; see ADR-2391).
// ADR-2413: with subagents on, `subagents` adds two Claude Code settings the control plane relies on: no nesting
// (CLAUDE_CODE_MAX_SUBAGENT_SPAWN_DEPTH=1) and at most `maxConcurrent` agents at once. They are typed fields on purpose:
// `extra` cannot carry a CLAUDE_CODE_* name, so a test harness or a setting cannot set them.
// ADR-3272: always CLAUDE_CODE_EMIT_SESSION_STATE_EVENTS=1 (it says when nothing is left to do),
// CLAUDE_CODE_MCP_AUTO_BACKGROUND_MS=0 (a tool call stays in its turn) and CLAUDE_CODE_FORK_SUBAGENT=0 (no agent has the
// orchestrator's own tools).
struct SubagentVariables {
    int maxConcurrent = 2;
};
struct SessionVariables {
    std::string projectDirName;
    std::optional<SubagentVariables> subagents;
    std::vector<std::pair<std::string, std::string>> extra;
};
[[nodiscard]] Result<std::vector<std::string>> accountEnvironment(const std::filesystem::path& configDir,
                                                                  const std::vector<std::string>& baseEnv,
                                                                  const SessionVariables& session);

// This process's environment, as `environ` holds it.
[[nodiscard]] std::vector<std::string> processEnvironment();
// The value of `name` in `env`, or empty.
[[nodiscard]] std::string environmentValue(const std::vector<std::string>& env, std::string_view name);

} // namespace avgen::ai::claude_env
