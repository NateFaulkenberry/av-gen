#pragma once

// What Studio's Claude roles may read beyond the project (ADR-3085, ADR-3086).
//
// The person lists folders the assistant may READ (Settings > Claude > Readable folders; `~/Desktop` and `~/Documents/AV Gen` by default). Each is
// passed to Claude Code as `--add-dir <folder>` and allowed as `Read(//<folder>/**)`; Claude Code applies a Read rule to
// Glob and Grep as well, and a folder's rule covers everything under it, so a subfolder made later needs no new grant.
// Nothing here grants a write: no role has Edit, Write or Bash.
//
// Some places stay closed whatever the setting says: each is passed as a `--disallowedTools` rule, which Claude Code
// applies to Read, Glob and Grep and which wins over any allow and any `--add-dir`:
//
//   <home>/.claude  <home>/Library/Keychains  <home>/.ssh  <home>/.aws  <home>/.config/gh
//   <home>/Library/Application Support/avgen  (Studio's preferences and its Claude account folders)
//   Studio's preferences folder when it is somewhere else (AVGEN_PREFS_DIR), and the art lane's scratch folders
//
// for both the HOME the child runs with and the account's own home (getpwuid), each as written and as resolved. A setting
// entry is refused when it is, or resolves through a symlink to, a broad root (/, the home itself, /Users, /System, ...),
// a place inside a closed one, or a place that contains one. Claude Code itself refuses a Read whose path resolves
// through a symlink to a place outside the allowed folders, and `..` is resolved before any rule is matched (both proved
// by the [.claude-cli] contract case on 2.1.330).
//
// Rule syntax (Claude Code 2.1.330, proved by the contract case): `//` starts an absolute path; a single `/` is relative
// to the settings source, so `Read(/abs/x/**)` matches nothing. A path that holds a character the rule language treats
// specially (`( ) , * ? [ ] { } \ !` or a control character) cannot be written as a rule safely: such a folder is refused,
// and when a closed place's own path has one, no extra folder is granted at all.

#include "core/error.hpp"

#include <array>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {

// The setting's default (ADR-3085, amended 2026-12-19): the person's Desktop and their AV Gen projects folder.
inline constexpr std::array<const char*, 2> kDefaultReadableFolders{"~/Desktop", "~/Documents/AV Gen"};

struct FileAccessEnv {
    std::filesystem::path home;        // the HOME the child gets (absolute; empty: none)
    std::filesystem::path accountHome; // the account's own home (getpwuid); often the same
    std::filesystem::path prefsDir;    // Studio's preferences folder in use (empty: none)
    std::filesystem::path tempDir;     // where the art lane makes its scratch folders (empty: none)
};

// This process's: HOME, getpwuid's home, `prefsDir`, and the temporary folder.
[[nodiscard]] FileAccessEnv currentFileAccessEnv(const std::filesystem::path& prefsDir);

// The closed places, as rule paths (absolute, lexically normal; the art scratch entry ends in `avgen-art-*`). Each place
// appears as written and, when it differs, as resolved.
[[nodiscard]] std::vector<std::string> deniedReadPaths(const FileAccessEnv& env);

// A path the rule language can carry: absolute, no `( ) , * ? [ ] { } \ !` and no control character.
[[nodiscard]] bool rulePathSafe(std::string_view path);
// "Read(//<path>/**)": everything under `path`, and `path` itself for Glob and Grep.
[[nodiscard]] std::string readRule(std::string_view path);

// `~` or `~/...` against `home`, or an absolute path; lexically normal, no trailing separator. A relative or empty entry
// is refused.
[[nodiscard]] Result<std::filesystem::path> expandFolderEntry(std::string_view entry, const std::filesystem::path& home);

// One setting entry, checked: it exists and is a folder; it is not a broad root and does not resolve to one; it is not
// inside a closed place and does not contain one (as written and as resolved); its path can be written as a rule.
// Returns the resolved folder. The message says why not, in words for the person.
[[nodiscard]] Result<std::filesystem::path> checkReadableFolder(std::string_view entry, const FileAccessEnv& env);

struct ReadAccess {
    std::vector<std::filesystem::path> folders; // resolved, each once, in the setting's order
    std::vector<std::string> denied;            // deniedReadPaths
    std::vector<std::string> refused;           // "<entry>: why", for the log
};
// The setting's entries, each checked. When a closed place cannot be written as a rule, `folders` is empty (and
// `refused` says why): a deny that might not match must not sit beside an allow.
[[nodiscard]] ReadAccess resolveReadAccess(const std::vector<std::string>& entries, const FileAccessEnv& env);

// A default entry (as written, one of kDefaultReadableFolders) whose folder is not there on this machine: skipped at
// launch without a refusal, a log line or a warning row in Settings, because most people have no such folder. An entry
// the person added is never told apart from a default one by anything but its text, so the same text gets the same
// treatment (ADR-3085 amendment).
[[nodiscard]] bool absentDefaultReadableFolder(std::string_view entry, const FileAccessEnv& env);

// What the orchestrator is told about `folders` (appended to its role text; "" when there are none): it may list, search
// and Read them, never write there, and the subagents it starts see the same list only if it names it.
[[nodiscard]] std::string readableFoldersRoleText(const std::vector<std::filesystem::path>& folders);

// True when `inner` is `outer` or under it (lexically, both normal and absolute).
[[nodiscard]] bool pathWithin(const std::filesystem::path& inner, const std::filesystem::path& outer);

} // namespace avgen::ai
