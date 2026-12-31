#pragma once

// One `claude -p` child for one project (U-20; the Claude accounts plan, section 2.2).
//
// Studio runs the unmodified Claude Code the person installed, as a child process:
//
//   claude -p --input-format stream-json --output-format stream-json --verbose
//          --model <setting> --effort <setting>
//          --mcp-config <run>/mcp.json --strict-mcp-config --setting-sources user
//          --replay-user-messages --settings <run>/settings.json   (ADR-3272)
//          --tools "Read,Glob,Grep,Task,ToolSearch,WebSearch,WebFetch[,TaskStop]"
//          --allowedTools "mcp__avgen__*,Read(//<project>/**)[,Read(//<readable folder>/**)...]
//                          [,Read(//<this session's tool-results folder>/**)...]
//                          [,Read(//<plugin>/skills/audio-analysis/**)],WebSearch,WebFetch"
//          --disallowedTools "Read(//<closed place>/**),..."   (ADR-3085: ai/file_access.hpp)
//          --permission-mode dontAsk --permission-prompts none
//          --append-system-prompt <AV Gen's role text> --add-dir <project> [--add-dir <readable folder>...]
//          (no --max-turns: ADR-2652)
//          --session-id <uuid> | --resume <absolute transcript path>
//
// with the project folder as its working directory, in a process group of its own, and the environment
// `claude_env::accountEnvironment` builds (credentials and nested-session markers scrubbed, CLAUDE_CONFIG_DIR the account's
// folder, CLAUDE_CODE_PROJECT_DIR_NAME the project's key).
//
// It reaches the engine through the attach endpoint (api/attach_endpoint.hpp): one endpoint per child, whose 0700
// run folder holds the socket and `mcp.json` (mode 0600). Its one server entry, `avgen`, runs
// `<relay> mcp --attach <socket>` with the ticket in its `env` block; the file is deleted as soon as the relay has
// attached. Every `tools/call` goes to the hook the session was given (Studio's ToolRunner).
//
// Lifetime. The child starts on the first `send` and stays while the project has work; `closeInput` ends it (the
// idle close, a usage limit) and the next `send` resumes the same conversation from its transcript's absolute path.
// `stop` ends it for good: the input closes, then the group is terminated after a grace. One child per project: a
// lock file beside the transcript records it, and a child a crashed Studio left behind is killed at the next launch.
//
// Messages. `send` writes the one that starts a request; `sendMore` writes another while the child works, without ever
// waiting for the child to read it (ADR-3272). What became of a message is what the stream says about its id, never that
// the write succeeded.
//
// Threads. `send`, `sendMore`, `flushInput`, `interrupt`, `closeInput` and `stop` from any one owner thread; `nextEvent` from one consumer.
// Two internal threads read stdout (into the event queue) and stderr (into a bounded tail).

#include "ai/agent_roles.hpp"
#include "ai/assistant_session.hpp"
#include "ai/claude_env.hpp"
#include "ai/delegation.hpp"
#include "ai/file_access.hpp"
#include "ai/claude_stream.hpp"
#include "api/attach_call.hpp"
#include "api/attach_endpoint.hpp"
#include "core/error.hpp"

#include <sys/types.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <string_view>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace avgen::api {
class Session;
} // namespace avgen::api

namespace avgen::ai {

// The MCP server name Studio's tools are offered under: Claude Code calls them `mcp__avgen__<tool>`.
inline constexpr const char* kClaudeMcpServer = "avgen";

struct ClaudeSessionConfig {
    std::filesystem::path executable;      // the person's `claude`
    std::filesystem::path configDir;       // the account's CLAUDE_CONFIG_DIR (absolute)
    std::string account;                   // the account's id, for the journal; never a credential
    // The shared transcript store's root (`<prefs>/claude/transcripts`): a project's transcripts are in
    // `<transcriptsDir>/<projectKey>/`. Empty: the account folder's own `projects/<projectKey>/`.
    std::filesystem::path transcriptsDir;
    std::filesystem::path projectDir;      // the working directory, --add-dir and Read(//<project>/**)
    // ADR-3085: folders the person lets the assistant read (resolved and checked: ai/file_access.hpp). Each is an
    // --add-dir and a Read(//<folder>/**) rule; Read rules cover Glob and Grep, and everything under the folder.
    std::vector<std::filesystem::path> readableFolders;
    // ADR-3085: the closed places (ai/file_access.hpp deniedReadPaths), one --disallowedTools Read rule each.
    std::vector<std::string> deniedReads;
    // Studio's own data folders among `deniedReads` (ai/file_access.hpp studioDataPaths): the only closed places a launch
    // may open, and only for its session's tool-results folder (claudeToolResultsAccess).
    std::vector<std::string> studioData;
    std::string projectKey;                // CLAUDE_CODE_PROJECT_DIR_NAME
    std::string model;                     // --model, when set
    std::string effort;                    // --effort, when set
    std::string roleText;                  // --append-system-prompt
    std::filesystem::path relayExecutable; // the mcp.json command: Studio's own executable
    std::vector<std::string> relayArguments{"mcp", "--attach"}; // the socket path is appended
    std::filesystem::path runParentDir;    // where the attach run folder is made (absolute; short for AF_UNIX)
    std::vector<std::pair<std::string, std::string>> extraEnvironment; // the test harness's; scrubbed names dropped
    // U-4: the assistant may call the project lifecycle tools (open, create, close, save, save as). Off: the person's.
    bool offerProjectLifecycle = false;
    // ADR-2413: the delegated roles (Claude Code subagents, one inline MCP server each). Empty: no delegation, today's
    // launch exactly. `maxConcurrentAgents` is CLAUDE_CODE_MAX_CONCURRENT_SUBAGENTS.
    std::vector<AgentRole> agents;
    int maxConcurrentAgents = 2;
    // ADR-2452: Studio's skills plugin folder (absolute; studio_plugin.hpp), passed as `--plugin-dir` only with delegated
    // roles. Empty: no plugin, and the roles carry no skills.
    std::filesystem::path pluginDir;
    // Narrows what a role's connection is offered, beside the attach endpoint's own filter (api::AttachOptions::offered).
    std::function<bool(std::string_view role, std::string_view tool)> offered;
    // Fed by the stdout reader with every stream line (before it is queued); null: no delegation bookkeeping.
    std::shared_ptr<DelegationLedger> ledger;
    std::chrono::milliseconds stopGrace{3000};

    [[nodiscard]] Result<void> validate() const;
    // The folder a project's transcripts and the child lock live in.
    [[nodiscard]] std::filesystem::path transcriptDir() const;
};

// The project key: "p-" and 16 hex digits of a hash of the folder's real path. Stable for a folder, short, and one
// path component (CLAUDE_CODE_PROJECT_DIR_NAME).
[[nodiscard]] std::string claudeProjectKey(const std::filesystem::path& projectDir);
// A fresh RFC 4122 version 4 UUID, for --session-id.
[[nodiscard]] std::string newClaudeSessionId();

// The session's own tool-results folder (where Claude Code saves an answer too large to hand over whole) as this launch
// grants it: `<configDir>/projects/<projectKey>/<sessionId>/tool-results`, and beside a resumed transcript too, each
// as written and as resolved (ai/file_access.hpp sessionToolResultsAccess). Every role may Read it, the art agent's guard
// included; nothing else of Studio's data folder is readable.
[[nodiscard]] ToolResultsAccess claudeToolResultsAccess(const ClaudeSessionConfig& config, const std::string& sessionId,
                                                        const std::optional<std::filesystem::path>& resume);

// The child's command line after argv[0]. `resume` set: --resume <path>; otherwise --session-id <sessionId>.
// `agentsFile`: the generated agents.json (--agents), passed when the config has delegated roles.
[[nodiscard]] std::vector<std::string> claudeArguments(const ClaudeSessionConfig& config,
                                                       const std::filesystem::path& mcpConfig,
                                                       const std::string& sessionId,
                                                       const std::optional<std::filesystem::path>& resume,
                                                       const std::optional<std::filesystem::path>& agentsFile = std::nullopt,
                                                       const std::filesystem::path& settingsFile = {});
// settings.json's text: no other Claude Code session of the person's may write to this one.
[[nodiscard]] std::string claudeSettings(const std::string& takeGuard = {});
// mcp.json's text: the one `avgen` server entry running the relay against `socket`, the ticket in its env block.
[[nodiscard]] std::string claudeMcpConfig(const ClaudeSessionConfig& config, const std::filesystem::path& socket,
                                          const std::string& ticket);

using ClaudeSessionEvent = AssistantEvent;

class ClaudeSession : public AssistantSession {
public:
    // `session` is the assistant's (not owned; outlives this); `hook` takes every tools/call.
    ClaudeSession(api::Session& session, api::AttachCallHook hook, ClaudeSessionConfig config);
    ~ClaudeSession() override; // stop()
    ClaudeSession(const ClaudeSession&) = delete;
    ClaudeSession& operator=(const ClaudeSession&) = delete;

    [[nodiscard]] const ClaudeSessionConfig& config() const { return config_; }
    [[nodiscard]] const std::string& account() const override { return config_.account; }

    // The conversation the next launch continues: a session id, resumed from its transcript when one is found
    // (`transcriptFor`), started new under that id otherwise. A new session gets a fresh id. Not while running.
    // `existing`: the conversation is known to have a transcript somewhere (the journal named it, or a launch of it
    // reached its init line), so a launch that cannot find one is a lost conversation (`transcriptLost`), not a new one.
    void setConversation(std::string sessionId, bool existing = false) override;
    [[nodiscard]] const std::string& conversation() const override { return sessionId_; }
    // The conversation's child reached its init line: it has a transcript from now on.
    void markEstablished() override { established_ = true; }
    [[nodiscard]] bool established() const override { return established_; }
    // True when the next launch would have to start an established conversation afresh: no transcript is found.
    [[nodiscard]] bool transcriptLost() const override { return established_ && !running() && !transcriptFor(sessionId_); }
    // Where the conversation's transcript is now, if anywhere: the one this session last ran (an account switch
    // resumes from its absolute path), the shared store, then the account folder's own projects/.
    [[nodiscard]] std::optional<std::filesystem::path> transcriptFor(const std::string& sessionId) const;
    // Remember a transcript found elsewhere (the previous account's, after a switch).
    void rememberTranscript(std::filesystem::path path) { knownTranscript_ = std::move(path); }

    // One user message. Starts the child first (new, or resuming the conversation) when none is running.
    // `uuid` names the message in the stream.
    [[nodiscard]] Result<void> send(const std::string& text, const std::string& uuid) override;
    // Another message for the running child. Never blocks: what the pipe does not take is written by `flushInput`. False when
    // the child is gone or its input is closed.
    [[nodiscard]] bool sendMore(const std::string& text, const std::string& uuid) override;
    void flushInput() override;
    // Some of a message is still waiting for room in the pipe: the child does not have it.
    [[nodiscard]] bool hasUnwritten() const override { return !unwritten_.empty(); }
    // The next event, waiting up to `wait`. Exited comes once per launch, after its last stream event.
    [[nodiscard]] std::optional<ClaudeSessionEvent> nextEvent(std::chrono::milliseconds wait) override;
    // Drops queued events (from a launch that is over).
    void discardEvents() override;

    [[nodiscard]] bool running() const override;
    [[nodiscard]] pid_t pid() const;
    [[nodiscard]] std::uint64_t launches() const override { return launches_; }
    [[nodiscard]] bool lastLaunchResumed() const override { return std::find(argv_.begin(), argv_.end(), "--resume") != argv_.end(); }
    // When the last message was sent or the last event arrived.
    [[nodiscard]] std::chrono::steady_clock::time_point lastActivity() const override;

    // SIGINT to the child: ends its turn ("send SIGINT ... before you stop the process").
    void interrupt() override;
    // Closes the child's input: it finishes and exits. The next send resumes.
    void closeInput() override;
    // A usage limit (plan section 6): closes the input, and if the child has not ended within `grace` (20 s in
    // Studio), SIGTERM to its process group, then SIGKILL two seconds later. Its own group only: Claude Code and the
    // relay it started, nothing else.
    void closeInputThenEnd(std::chrono::milliseconds grace) override;
    // Closes the input, waits the grace, then terminates the group; the endpoint and the lock go with it.
    void stop() override;

    // The attach endpoint's events for the current launch (empty when none).
    [[nodiscard]] std::vector<api::AttachEvent> attachEvents() const;
    // The last few kilobytes the child wrote to stderr.
    [[nodiscard]] std::string stderrTail() const override;
    // The argv of the last launch (argv[0] included), for the log and the tests.
    [[nodiscard]] std::vector<std::string> lastArgv() const;

private:
    [[nodiscard]] Result<void> launch();
    void reap(bool force);
    void push(ClaudeSessionEvent event);

    api::Session* session_;
    api::AttachCallHook hook_;
    ClaudeSessionConfig config_;
    std::string sessionId_;
    std::optional<std::filesystem::path> knownTranscript_;

    std::unique_ptr<api::AttachEndpoint> endpoint_;
    // Written by the worker that launches or reaps the child, read by the main thread (running(), pid()).
    std::atomic<pid_t> pid_{-1};
    api::ProcessStartTime start_ = 0;
    int stdin_ = -1;
    std::string unwritten_; // of the child's input (`sendMore`)
    std::atomic<bool> exited_{true};
    std::uint64_t launches_ = 0;
    std::thread stdoutThread_;
    std::thread stderrThread_;
    std::thread ticketThread_;
    std::thread endThread_;
    std::atomic<bool> stopEnding_{false};
    bool established_ = false;
    std::atomic<bool> stopTicketWatch_{false};
    std::filesystem::path mcpConfig_;
    std::filesystem::path agentsFile_;
    std::filesystem::path lockFile_;
    std::vector<std::string> argv_;

    mutable std::mutex mutex_; // events_, stderr_, activity_
    std::condition_variable changed_;
    std::deque<ClaudeSessionEvent> events_;
    std::string stderr_;
    std::chrono::steady_clock::time_point activity_ = std::chrono::steady_clock::now();
};

} // namespace avgen::ai
