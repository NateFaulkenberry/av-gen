#pragma once

// Claude accounts (ADR-2298; programme 114, slice C0.1, PLAN section 3 and option (b)).
//
// Studio runs the unmodified Claude Code the person installed, and each account is one Claude Code configuration
// folder of its own (`CLAUDE_CONFIG_DIR`) under Studio's preferences. Signing in is Claude Code's own browser flow
// (`claude auth login`, run as a child with that folder set); the credential is wherever Claude Code keeps it for that
// folder. Studio never reads, stores or passes a token, never reads the Keychain, and never touches `~/.claude`:
//
//   * every launch sets `CLAUDE_CONFIG_DIR` explicitly (an account's folder, or `<prefs>/claude/no-account` for the
//     version check), so the Mac's default login is never read or written;
//   * the credential variables that outrank a stored login are scrubbed from the child's environment;
//   * the settings section holds ids and labels only, and its reader refuses anything token-shaped;
//   * a child's output is read for `auth status`'s JSON and `--version`, and is never written anywhere.
//
// ImGui-free and window-free: the Settings section and the project bar's account menu draw from `ClaudeAccounts`, and
// the CPU suite drives it against a fake `claude` (tests/support/fake-claude/claude). It depends on nothing in src/ai,
// so it can move there unchanged if programme 113 asks for it.
//
// The assistant (U-20, ai/control_plane) runs on the active account's folder; Application::applyClaudeSettings points
// it there.

#include "ai/file_access.hpp"
#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <sys/types.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::app::claude {

// Where to install Claude Code from: the official setup page. Studio links to it and never downloads anything.
inline constexpr const char* kInstallDocsUrl = "https://code.claude.com/docs/en/setup";
// The first version whose `auth status` reports `loginExpiresAt` (PLAN section 3).
inline constexpr const char* kMinimumVersion = "2.1.318";
// What the UI says about the active account (U-20: the assistant runs on it).
inline constexpr const char* kActiveNotUsedYet = "The assistant runs on this account.";
// What Settings > Claude says when no account is active.
inline constexpr const char* kNoActiveAccount = "Add an account to use the assistant.";

// ---- the settings section (`AppSettings::claude`) --------------------------------------------------------------------

struct AccountRecord {
    std::string id;    // "acc-<hex>": names the folder; never shown
    std::string label; // what the person typed
    friend bool operator==(const AccountRecord&, const AccountRecord&) = default;
};

// ADR-2451 (C2 Piece 6): one delegated agent's switch, model and effort (Settings > Claude > Agents). `model` is an alias
// Claude Code resolves ("fable", "opus", "sonnet", "haiku") or a full model name; `effort` is one of `kAgentEfforts`.
struct AgentChoice {
    bool enabled = true;
    std::string model;
    std::string effort;
    friend bool operator==(const AgentChoice&, const AgentChoice&) = default;
};

// The aliases and effort levels Settings offers, in order. A model Settings does not list (a full name typed into the
// settings file) is kept as it is.
inline constexpr std::array<std::string_view, 4> kAgentModels{"fable", "opus", "sonnet", "haiku"};
// "opus" as people read it, "Opus"; a full model name is shown as it is.
[[nodiscard]] std::string agentModelName(std::string_view model);
inline constexpr std::array<std::string_view, 5> kAgentEfforts{"low", "medium", "high", "xhigh", "max"};
// Agents at once: Claude Code's CLAUDE_CODE_MAX_CONCURRENT_SUBAGENTS (plan section 6.5).
inline constexpr int kAgentsAtOnceMin = 1;
inline constexpr int kAgentsAtOnceMax = 3;
inline constexpr int kAgentsAtOnceDefault = 3;
// A model name Studio will pass to `claude --model`: 1..64 of [A-Za-z0-9._:[]-], not starting with "-".
[[nodiscard]] bool validModelName(std::string_view model);
[[nodiscard]] bool validEffort(std::string_view effort);

// ADR-2419 (C2 Piece 3) and ADR-2451: Settings > Claude > Agents. The engine and art agents' switches, models and effort;
// how many run at once; and the art agent's Blender and blender-mcp ("" = found where they usually are). Studio never
// installs either Blender; without both the art agent has no Blender tools and Settings says why.
struct AgentSettings {
    AgentChoice engine{true, "sonnet", "medium"};
    AgentChoice art{true, "opus", "high"};
    AgentChoice reviewer{true, "opus", "high"}; // ADR-3371
    int atOnce = kAgentsAtOnceDefault;
    std::string blender;    // the Blender executable or its .app bundle
    std::string blenderMcp; // the blender-mcp launcher (inside its virtual environment)
    std::string houdini;    // ADR-3092: Houdini's hython ("" = the Houdini Launcher's default install)
    std::string designer;   // Substance 3D Designer's .app bundle ("" = /Applications; ADR-3093)
    std::string painter;    // Substance 3D Painter's .app bundle ("" = /Applications; ADR-3130)
    std::string materialLibrary; // a folder of Substance materials the person fills (absolute path; "" = none)
    std::string filmReader;      // ADR-3296: where the reader of filmed takes is installed ("" = not set up)
    bool filmReaderAgreed = false; // a person agreed to its licences, in Settings; without it filmReader is not used
    int painterVramMb = 2048; // Painter's --vram-budget, in MB (512..65536)
    friend bool operator==(const AgentSettings&, const AgentSettings&) = default;
};

// ADR-3085: Settings > Claude > Readable folders. Folders the assistant (the orchestrator and the engine agent) may list,
// search and read, everything under them included; never write. Entries are "~", "~/..." or absolute paths, kept as
// written (the default names ~/Documents/AV Gen of whoever runs Studio). Which entries are usable, and the places that stay
// closed whatever this says, are ai/file_access.hpp's to decide at each launch.
inline constexpr std::size_t kReadableFoldersMax = 32;
// A setting entry's shape: "~", "~/..." or absolute, 1..1024 bytes, no control character. Not whether it may be read.
[[nodiscard]] bool validFolderEntry(std::string_view entry);

struct ClaudeSettings {
    std::string executable;    // "" = find `claude` on PATH (then ~/.local/bin)
    std::string activeAccount; // an id, or "" for none
    std::vector<AccountRecord> accounts;
    // U-20: what the assistant passes Claude Code (--model, --effort; global, OQ7). No run caps (ADR-2652).
    std::string model = "opus";
    std::string effort = "high";
    AgentSettings agents;
    std::vector<std::string> readableFolders{ai::kDefaultReadableFolders.begin(), ai::kDefaultReadableFolders.end()}; // ADR-3085; an empty list is kept empty

    [[nodiscard]] nlohmann::json toJson() const;
    // Refuses a document with any token-shaped key or value (a hard failure, as `ai::AiSettings` does), and a label
    // that looks like a credential. Rows with an unusable id are dropped; an active id that names no row is cleared.
    [[nodiscard]] static Result<ClaudeSettings> fromJson(const nlohmann::json& doc);

    [[nodiscard]] const AccountRecord* find(std::string_view id) const;
    friend bool operator==(const ClaudeSettings&, const ClaudeSettings&) = default;
};

// True for a string that looks like a credential or names one: `sk-ant-...`, a JWT, a long opaque run, or a key such as
// "token", "secret", "apiKey", "oauth", "password", "credential", "refresh", "access". Used on keys and values.
[[nodiscard]] bool looksLikeCredential(std::string_view text);
[[nodiscard]] bool keyNamesCredential(std::string_view key);
// An id Studio could have made: `acc-` then 1..32 of [a-z0-9]. Anything else is never turned into a path.
[[nodiscard]] bool validAccountId(std::string_view id);
// A label is trimmed, 1..48 characters, not credential-shaped and not a duplicate (case-insensitive) of another's.
[[nodiscard]] Result<std::string> validateLabel(std::string_view label, const ClaudeSettings& settings,
                                                std::string_view exceptId = {});

// ---- the folders -----------------------------------------------------------------------------------------------------

//   <prefs>/claude/accounts/<id>/    one CLAUDE_CONFIG_DIR per account (mode 0700); its `projects` links to:
//   <prefs>/claude/transcripts/      the shared transcript store (option (b); C0.3 uses it)
//   <prefs>/claude/no-account/       the version check's CLAUDE_CONFIG_DIR: never signed in
[[nodiscard]] std::filesystem::path claudeRoot(const std::filesystem::path& prefsDir);
[[nodiscard]] std::filesystem::path accountsRoot(const std::filesystem::path& prefsDir);
[[nodiscard]] std::filesystem::path accountDir(const std::filesystem::path& prefsDir, std::string_view id);
[[nodiscard]] std::filesystem::path transcriptsDir(const std::filesystem::path& prefsDir);
[[nodiscard]] std::filesystem::path noAccountDir(const std::filesystem::path& prefsDir);

// ---- the binary ------------------------------------------------------------------------------------------------------

struct BinaryLocation {
    std::filesystem::path path; // empty when not found
    bool configured = false;    // from Settings rather than found on PATH
    std::string problem;        // why a configured path cannot be used
};
// A configured path must name an executable file; otherwise the first executable `claude` on `pathEnv`, then
// `<home>/.local/bin/claude` (the native installer's launcher).
[[nodiscard]] BinaryLocation locateClaude(std::string_view configured, std::string_view pathEnv,
                                          const std::filesystem::path& home);
// "2.1.330 (Claude Code)" -> "2.1.330"; "" when the text has no version at the start.
[[nodiscard]] std::string parseVersion(std::string_view text);
// Dotted numeric comparison: -1, 0, 1.
[[nodiscard]] int compareVersions(std::string_view a, std::string_view b);

// ---- the launch ------------------------------------------------------------------------------------------------------

struct Launch {
    std::filesystem::path executable;
    std::vector<std::string> argv; // argv[0] is the executable
    std::vector<std::string> env;  // "NAME=value", complete
    std::filesystem::path configDir;
};
// `baseEnv` is the parent's environment ("NAME=value"). The environment is `ai::claude_env::accountEnvironment`'s
// (scrubbed, CLAUDE_CONFIG_DIR set to `configDir`); an empty or relative folder, or no executable, is refused.
[[nodiscard]] Result<Launch> makeLaunch(const std::filesystem::path& executable, const std::filesystem::path& configDir,
                                        const std::vector<std::string>& args, const std::vector<std::string>& baseEnv);

// ---- account state ---------------------------------------------------------------------------------------------------

enum class AccountState : std::uint8_t {
    Unknown,   // not checked yet, or Claude Code is not installed
    Checking,  // `auth status` running
    SignedIn,
    SignedOut,
    Expired,   // signed in once; the login has lapsed
    SigningIn, // `auth login` running: the person finishes it in the browser
    SigningOut,
    Removing,
    Error,     // the last command failed; `detail` says how
};
[[nodiscard]] const char* accountStateText(AccountState s); // "Signed in", "Not signed in", "Expired", ...

struct AccountStatus {
    AccountState state = AccountState::Unknown;
    std::string email;        // from `auth status`, live; never stored
    std::string organisation; // likewise
    std::string authMethod;
    std::optional<std::chrono::system_clock::time_point> loginExpiresAt;
    std::string detail; // an error's message, or a note
};
// `claude auth status` (JSON by default) and its exit code. `loginExpiresAt` may be epoch seconds, epoch milliseconds
// or an ISO-8601 string; a past expiry is Expired whatever `loggedIn` says.
[[nodiscard]] AccountStatus parseAuthStatus(std::string_view output, int exitCode,
                                            std::chrono::system_clock::time_point now);
// "Sign in again by 12 Dec 2026" when an expiry is known, else "".
[[nodiscard]] std::string expiryText(const AccountStatus& status);

// ---- the model ------------------------------------------------------------------------------------------------------

struct BinaryInfo {
    BinaryLocation location;
    std::string version;    // "" until `--version` answered
    bool checking = false;
    [[nodiscard]] bool installed() const { return !location.path.empty(); }
    [[nodiscard]] bool tooOldFor(std::string_view least) const { return !version.empty() && compareVersions(version, least) < 0; }
    [[nodiscard]] bool tooOld() const { return tooOldFor(kMinimumVersion); }
};

// One child process: posix_spawn in its own process group, stdin /dev/null, stdout and stderr into one pipe.
class Child {
public:
    Child() = default;
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    Child(Child&& other) noexcept;
    Child& operator=(Child&& other) noexcept;
    ~Child();

    [[nodiscard]] static Result<Child> start(const Launch& launch);
    // Drains output and reaps. True once the child has exited (then `exitCode()` and `output()` are final).
    bool poll();
    void terminate(); // SIGTERM to the group; SIGKILL after a short grace
    [[nodiscard]] bool running() const { return pid_ > 0 && !exited_; }
    [[nodiscard]] int exitCode() const { return exitCode_; }
    [[nodiscard]] const std::string& output() const { return output_; }

private:
    void close();
    pid_t pid_ = -1;
    int fd_ = -1;
    bool exited_ = false;
    int exitCode_ = -1;
    std::string output_;
};

class ClaudeAccounts {
public:
    // `settings` is the AppSettings section, owned by the host and saved by it when `poll` or an action says so.
    // `environment` is the parent's environment, `home` the user's home (for ~/.local/bin only).
    ClaudeAccounts(std::filesystem::path prefsDir, ClaudeSettings& settings, std::vector<std::string> environment,
                   std::filesystem::path home);
    ClaudeAccounts(const ClaudeAccounts&) = delete;
    ClaudeAccounts& operator=(const ClaudeAccounts&) = delete;
    ~ClaudeAccounts(); // ends any running child (a sign-in in progress is cancelled)

    // Find the binary again (after the path setting changes) and ask its version; then check every account.
    void refresh();
    // `auth status` for one account, or all.
    void checkStatus(std::string_view id);
    void checkAll();

    // Creates the folder and the record (the first account becomes active). Returns the new id. The host saves.
    Result<std::string> add(std::string_view label);
    Result<void> rename(std::string_view id, std::string_view label);
    Result<void> setActive(std::string_view id);
    // Claude Code's own flow: `claude auth login` with this account's folder. The row reads Signing in until it exits.
    Result<void> signIn(std::string_view id);
    void cancelSignIn(std::string_view id);
    Result<void> signOut(std::string_view id);
    // `auth logout` first; the folder is deleted (only this account's) after it succeeds. With `force`, a failed or
    // impossible sign-out (Claude Code missing) still removes the folder, and the status says the credential may
    // remain where Claude Code kept it.
    Result<void> remove(std::string_view id, bool force = false);

    // Once a frame: drains and reaps children. True when the settings changed since the last poll (by an action or a
    // finished child) and the host should save them.
    bool poll(std::chrono::system_clock::time_point now = std::chrono::system_clock::now());
    // For tests and headless use: work until nothing is running or the timeout passes (a change is still reported by
    // the next `poll`). True when idle.
    bool waitIdle(std::chrono::milliseconds timeout);
    [[nodiscard]] bool busy() const;

    [[nodiscard]] const BinaryInfo& binary() const { return binary_; }
    [[nodiscard]] const ClaudeSettings& settings() const { return settings_; }
    [[nodiscard]] AccountStatus status(std::string_view id) const;
    [[nodiscard]] const std::filesystem::path& prefsDir() const { return prefsDir_; }
    // The last action's message for the person ("Personal signed out.").
    [[nodiscard]] const std::string& message() const { return message_; }

private:
    enum class Op : std::uint8_t { Version, Status, Login, Logout };
    struct Running {
        Op op;
        std::string id; // "" for Version
        Child child;
        bool removeAfter = false;
        bool force = false;
        bool cancelled = false;
        bool quiet = false; // stopped for a removal: no follow-up
    };
    void pump(std::chrono::system_clock::time_point now);
    void stopQuietly(std::string_view id);
    Result<Launch> launchFor(std::string_view id, std::vector<std::string> args) const;
    Result<void> startOp(Op op, std::string_view id, std::vector<std::string> args, bool removeAfter = false,
                         bool force = false);
    bool finish(Running& r, std::chrono::system_clock::time_point now);
    bool eraseAccount(std::string_view id);
    [[nodiscard]] std::string labelOf(std::string_view id) const;
    [[nodiscard]] bool opRunning(std::string_view id) const;

    std::filesystem::path prefsDir_;
    ClaudeSettings& settings_;
    std::vector<std::string> environment_;
    std::filesystem::path home_;
    BinaryInfo binary_;
    std::map<std::string, AccountStatus, std::less<>> status_;
    std::vector<Running> running_;
    std::string message_;
    bool changed_ = false;
};

} // namespace avgen::app::claude
