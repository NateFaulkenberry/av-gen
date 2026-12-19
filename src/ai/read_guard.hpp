#pragma once

// The art agent's read guard (ADR-3087).
//
// Claude Code's permission rules belong to the session, so a folder the person lets the assistant read (ai/file_access)
// would be readable by every subagent's Read, the art agent's too; an agent definition's own `disallowedTools` cannot
// narrow a tool to a path (Claude Code 2.1.330 drops the whole tool). So the art agent's definition carries a PreToolUse
// hook for Read, Glob and Grep that runs
//
//   '<studio executable>' agent-read-guard '<project>' ['<this session's tool-results folder>'...] || exit 2
//
// It reads the hook's JSON on stdin and allows (exit 0) only a path that resolves, symlinks and `..` included, inside
// the project folder or one of the folders named after it (the session's own tool-results folder, where Claude Code
// saves an answer too large to hand over whole: ai/file_access.hpp sessionToolResultsAccess); anything else, and anything it cannot read or parse, is blocked (exit 2, the reason on stderr,
// which Claude Code hands the agent). `|| exit 2` keeps it closed when the executable cannot run at all. An allowed call
// still goes through the session's own rules (the closed places stay closed).
//
// Standalone: nlohmann::json and the standard library only, so the test relay helper can carry it as well.

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace avgen::ai {

inline constexpr const char* kReadGuardCommand = "agent-read-guard";

// "" when the hook input's call stays inside `root`; otherwise why not.
[[nodiscard]] std::string readGuardRefusal(const nlohmann::json& hookInput, const std::filesystem::path& root);
// The same, inside any of `roots` (the project first).
[[nodiscard]] std::string readGuardRefusal(const nlohmann::json& hookInput, const std::vector<std::filesystem::path>& roots);

// `<exe> agent-read-guard <root> [<folder>...]`: the hook. Exit 0 allows, 2 blocks.
[[nodiscard]] int runAgentReadGuard(int argc, char** argv);

// The hook's shell command: `'<executable>' agent-read-guard '<root>' ['<folder>'...] || exit 2`, each path single-quoted
// for /bin/sh.
[[nodiscard]] std::string readGuardShellCommand(const std::filesystem::path& executable, const std::filesystem::path& root,
                                                const std::vector<std::filesystem::path>& alsoReadable = {});

} // namespace avgen::ai
