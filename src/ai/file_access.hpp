#pragma once

// What Studio's Claude roles may read beyond the project (ADR-3085, ADR-3086).
//
// The person lists folders the assistant may READ (Settings > Folders and files; `~/Documents/AV Gen` by default). Each is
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
// for both the HOME the child runs with and the account's own home (getpwuid), each as written and as resolved. One
// folder inside Studio's preferences is opened per launch, read-only: that session's own tool-results folder, where
// Claude Code saves an answer too large to hand over (sessionToolResultsAccess below; ADR-3101). A setting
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
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::ai {

// The setting's default (ADR-3085, amended 2026-12-28): the person's AV Gen projects folder. The Desktop is read only when
// the person adds it.
inline constexpr std::array<const char*, 1> kDefaultReadableFolders{"~/Documents/AV Gen"};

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
    std::vector<std::filesystem::path> shared;  // sharedFolders
    std::vector<std::string> refused;           // "<entry>: why", for the log
};
// The setting's entries, each checked. When a closed place cannot be written as a rule, `folders` is empty (and
// `refused` says why): a deny that might not match must not sit beside an allow.
[[nodiscard]] ReadAccess resolveReadAccess(const std::vector<std::string>& entries, const FileAccessEnv& env);

// Folders that hold far more than one project: the disk's own, the home folder, and the ones macOS makes in it (Desktop,
// Downloads, Documents, ...). The open project's folder is an assistant's to read and write, so a project file lying loose
// in one of these would hand over all of it (ADR-3449).
[[nodiscard]] std::vector<std::filesystem::path> sharedFolders(const FileAccessEnv& env);
// `folder` is one of `shared`, holds one, or is the top of another disk: too much to be a project's folder. By name and by
// identity (letter case, a link). Only looks at the folder's entry, never into it.
[[nodiscard]] bool tooWideForAgents(const std::filesystem::path& folder, const std::vector<std::filesystem::path>& shared);
// The person's words for it, in the message box and when a request is refused.
inline constexpr const char* kProjectNeedsFolder = "The agents can't work here: this project needs a folder of its own.";

// A default entry (as written, one of kDefaultReadableFolders) whose folder is not there on this machine: skipped at
// launch without a refusal, a log line or a warning row in Settings, because most people have no such folder. An entry
// the person added is never told apart from a default one by anything but its text, so the same text gets the same
// treatment (ADR-3085 amendment).
[[nodiscard]] bool absentDefaultReadableFolder(std::string_view entry, const FileAccessEnv& env);

// The closed places as one test on a file (ADR-3192): the engine tools ask it about every path a read root or a readable
// folder would let them open, with the same list each Claude launch turns into deny rules. By name (as written and as
// resolved, both in the list) and by identity: a folder above the file that IS a closed place, whatever spelling
// (letter case on a case-insensitive disk) reached it.
class ClosedPlaces {
public:
    ClosedPlaces() = default;
    explicit ClosedPlaces(std::vector<std::string> denied);
    // `file` is absolute, with links resolved. It need not exist.
    [[nodiscard]] bool holds(const std::filesystem::path& file) const;

private:
    std::vector<std::string> denied_;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ids_; // device and inode of each closed place that exists
};

// What the orchestrator is told about `folders` (appended to its role text; "" when there are none): it may list, search
// and Read them, never write there, and the subagents it starts see the same list only if it names it.
[[nodiscard]] std::string readableFoldersRoleText(const std::vector<std::filesystem::path>& folders);

// Studio's own data folders among the closed places: the preferences folder in use and
// `<home>/Library/Application Support/avgen`, each as written and as resolved. The only closed places that may be opened,
// and only for one folder each launch: the session's own tool-results folder (sessionToolResultsAccess).
[[nodiscard]] std::vector<std::string> studioDataPaths(const FileAccessEnv& env);

// Where Claude Code saves an answer too large to hand to the model whole: `<CLAUDE_CONFIG_DIR>/projects/<project key>/
// <session id>/tool-results/`, with the account's `projects` a link to Studio's shared transcripts store. Its message
// tells the model to Read that file, and every role's Read of it was refused: it is inside Studio's preferences folder,
// which is a closed place (ADR-3085) and a deny wins over any allow.
//
// What this gives back for one launch: the folder (each candidate as written and as resolved) to allow as a Read rule,
// and the closed places with the Studio data entries that contain it taken out. Nothing else of Studio's data folder
// becomes readable: under `--permission-mode dontAsk` a Read no allow rule covers is refused, and no other allow can
// reach inside it -- a readable folder that touches a closed place is refused when checked, and when the project folder
// (or a readable folder) touches a Studio data entry that would be taken out, nothing is granted and every deny stays.
// Also nothing is granted when a folder's path cannot be written as a rule, or when a closed place that is not Studio's
// own data contains it.
struct ToolResultsAccess {
    std::vector<std::filesystem::path> folders; // the Read rules to add (as written, then as resolved); empty: none
    std::vector<std::string> denied;            // the closed places for this launch
    std::string withheld;                       // why nothing was granted ("" when granted)
};
[[nodiscard]] ToolResultsAccess sessionToolResultsAccess(const std::vector<std::filesystem::path>& candidates,
                                                         const std::filesystem::path& projectDir,
                                                         const std::vector<std::filesystem::path>& readableFolders,
                                                         const std::vector<std::string>& deniedReads,
                                                         const std::vector<std::string>& studioData);

// The app's own content folders (its looks and its source tree's assets/), closed to every role's Read, Glob and Grep
// (the owner's decision of 2026-12-19: agents are offered nothing that ships with the app). Each folder that exists, as
// written and as resolved, when its path can be written as a rule; a folder that holds `projectDir` (the person opened a
// project there) is left open, so the open project stays readable.
[[nodiscard]] std::vector<std::string> appContentDenials(const std::vector<std::filesystem::path>& folders,
                                                         const std::filesystem::path& projectDir);

// Folders inside the default readable one that are left out of what every role reads and searches: the projects kept in
// `<home>/Documents/AV Gen/Examples`. Closed like the app's own content (an open project inside one is still readable). A
// folder the person lists that is, or is inside, one of these takes it back.
[[nodiscard]] std::vector<std::filesystem::path> leftOutFolders(const std::vector<std::string>& entries,
                                                                const std::filesystem::path& home);

// True when `inner` is `outer` or under it (lexically, both normal and absolute).
[[nodiscard]] bool pathWithin(const std::filesystem::path& inner, const std::filesystem::path& outer);

} // namespace avgen::ai
