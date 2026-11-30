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
#include <string>
#include <string_view>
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

} // namespace avgen::ai::claude_env
