#pragma once

// The AI control plane (ADR-094; U-20): the one object the application owns, and the seam every other part of AV
// Gen sees.
//
// Since U-20 the assistant is Claude Code: an unmodified `claude -p` child per project (ai/claude_session), signed in
// with the person's own Claude account through Claude Code's own flow. AV Gen never reads, stores or passes a token.
// The plane keeps the task API the Create workspace and the panels read -- submit, currentTask, history, cancel,
// approve, reject, modify, regenerate, AgentTask and Activity -- and underneath:
//
//   submit(request)  -> one stream-json user message: the request, its briefing and the ambient context
//   the model turns  -> Claude Code's loop
//   the tool calls   -> the attach endpoint -> ToolRunner (ai/tool_runner) -> the assistant's api::Session
//   the states       -> Preparing at send; WaitingForModel / ExecutingTools from the runner; the iteration's transaction
//                       closes when the request is finished (ai/request_flow: no turn, no agent, nothing unread): commit on
//                       success, roll back on Stop or failure
//   deliver(message) -> another user message into the running request (ADR-3272)
//   Modify/Regenerate-> a new user message in the same Claude session
//   a usage limit    -> Paused, the transaction still open; resume (on another account) or stop (keep, or undo)
//
// It holds the assistant's `api::Session` (ADR-2153) on a host (Studio's EngineHost, or one of its own), the runner,
// the Claude session and the current task. It makes the two guarantees the brief cares most about:
//
//   - **The assistant is optional.** With no Claude Code or no account set up, everything works: the panel says why,
//     the tool registry is fully populated and testable, and nothing else in AV Gen changes behaviour.
//   - **Nothing blocks a real-time thread.** The frame loop calls `pump()`, which runs queued tool bodies under a
//     time budget; the iteration is driven on a JobSystem worker and the tool calls on the runner's.

#include "ai/agent_task.hpp"
#include "ai/agent_roles.hpp"
#include "ai/file_access.hpp"
#include "ai/claude_session.hpp"
#include "ai/gemini_session.hpp"
#include "ai/delegation.hpp"
#include "ai/claude_stream.hpp"
#include "ai/main_thread_queue.hpp"
#include "ai/tool_api.hpp"
#include "ai/tool_runner.hpp"
#include "ai/transaction.hpp"
#include "api/engine_host.hpp"
#include "api/session.hpp"

#include <chrono>
#include <filesystem>
#include <functional>
#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace avgen::app {
class Engine;
class JobSystem;
} // namespace avgen::app

namespace avgen::ai {

// Where the plane runs Claude Code, resolved by the application from the settings and the account folders.
struct ClaudeSetup {
    std::filesystem::path executable;     // the person's `claude`
    std::filesystem::path configDir;      // the active account's CLAUDE_CONFIG_DIR
    std::string account;                  // its id (for the journal and the pause banner)
    std::filesystem::path transcriptsDir; // the shared transcript store; empty: the account folder's projects/
    std::string model;
    std::string effort;
    std::vector<std::pair<std::string, std::string>> extraEnvironment; // the test harness's; credentials dropped
    // Where each account's last rate_limit_info is written (`<prefs>/claude/usage`); empty: not written.
    std::filesystem::path usageDir;
    // After a usage limit closes the child's input: how long before its process group is terminated.
    std::chrono::milliseconds limitGrace{20'000};
    bool operator==(const ClaudeSetup&) const = default;
};

// Where the plane runs Gemini (ADR-3400): the person's own Antigravity CLI. Nothing of its sign-in is here.
struct GeminiSetup {
    std::filesystem::path executable; // the person's `agy`
    std::string signer = kGoogleSigned; // what its signature must satisfy
    std::filesystem::path home;       // whose sign-in it is
    std::string model;                // "gemini-helium"; empty: the default
    std::string effort;               // empty: high
    AgentPlan agents;                 // empty models: the orchestrator's
    // The person read what goes to Google and agreed. Until then nothing is sent, whoever asks.
    bool noticeAccepted = false;
    std::vector<std::pair<std::string, std::string>> extraEnvironment; // the test harness's
    std::filesystem::path usageDir;   // as ClaudeSetup's
    std::chrono::milliseconds limitGrace{20'000};
    bool operator==(const GeminiSetup&) const = default;
};

// The conversation a project's assistant continues: what the journal's `session` record holds.
struct ClaudeConversation {
    std::string claudeSession;    // the Claude Code session id (Gemini: agy's conversation); empty before the first message
    std::string account;          // the account it last ran on
    std::uint64_t generation = 0; // bumps when either changes
    // OQ6: the last time a transcript could not be used, the new session was briefed from the journal. `replaced` is
    // the session it replaced. Studio's banner says the context was carried as a summary, not verbatim.
    bool summarised = false;
    std::string replaced;
};

// What Studio's assistant runs as (ADR-2153; ADR-2320: ClientKind::StudioAgent, never liveControl, no grants, no
// performance mode; the live-policy exemption kept until E5): the open project's folder readable and writable
// (owner decision 1), child processes allowed (the live profiler, as before), no other roots.
// `Application::initControlPlane` adds the editor's read and write roots to this.
[[nodiscard]] api::SessionOptions studioSessionOptions();

class ControlPlane {
public:
    // `jobs` may be null (a headless session or a test), in which case `submit()` refuses and a caller drives
    // `runTaskBlocking` itself. `options` are the session's, fixed from here on.
    ControlPlane(app::Engine& engine, app::JobSystem* jobs, api::SessionOptions options = studioSessionOptions());
    // ADR-2165: the assistant's session on a host someone else owns -- Studio's EngineHost. The host outlives the plane.
    ControlPlane(api::EngineHost& host, app::JobSystem* jobs, api::SessionOptions options = studioSessionOptions());
    ~ControlPlane();
    ControlPlane(const ControlPlane&) = delete;
    ControlPlane& operator=(const ControlPlane&) = delete;

    // ---- configuration -------------------------------------------------------------------------
    // Where Claude Code runs. Applies to the next message: a running child is ended once no task needs it, and the
    // next message resumes the same conversation (by its transcript's absolute path) on the new account.
    void setClaude(ClaudeSetup setup);
    [[nodiscard]] ClaudeSetup claude() const;
    // ADR-3400: which assistant the next request is given to. A request keeps the one it was given to, through a pause too, and
    // the other's conversation stays as it is. False, with nothing changed, while a request runs, waits or is paused.
    bool setAssistant(AssistantKind kind);
    [[nodiscard]] AssistantKind assistant() const;
    void setGemini(GeminiSetup setup);
    [[nodiscard]] GeminiSetup gemini() const;
    // The person knows that this project's chat, notes and pictures now go to Google. A project whose folder was not named here
    // is not sent (an empty path: the chat before a project is open). The app names one with no Claude chat by itself.
    void allowProjectForGemini(std::optional<std::filesystem::path> folder); // empty: no project
    // What the other assistant did in this project since `kind` last worked in it, told to it with its next request. The
    // journal's; unset: the plane's own requests of this run. Empty: nothing. Called on the worker.
    void setHandover(std::function<std::string(AssistantKind kind)> handover);
    // The relay Claude Code starts as its MCP server: Studio's own executable, `mcp --attach`.
    void setRelay(std::filesystem::path executable, std::vector<std::string> arguments = {"mcp", "--attach"});
    // ADR-2452: Studio's skills plugin folder (studio_plugin.hpp), resolved by the app; empty: no skills.
    void setStudioPluginDir(std::filesystem::path dir);
    // U-4 (ADR-2391): whether the assistant may call the project lifecycle tools. Off by default (plan J7): the person
    // opens, closes and saves. On, the engine's refusal to discard unsaved work or write over a file is a decision the
    // person answers, never a default. Applies to the next message.
    void setAgentMayChangeProject(bool allowed);
    // ADR-2413 and ADR-2451: the delegated roles (the `engine` and `art` Claude Code subagents): each one's switch, model and
    // effort, and how many may run at once. On by default; with both off the child launches exactly as it did before
    // delegation. Applies to the next message.
    void setAgents(AgentPlan plan);
    // ADR-3085: the folders the person lets the assistant read (Settings > Claude; entries such as "~/Desktop") and the
    // environment the closed places are worked out from. Each launch checks every entry again (ai/file_access.hpp), so
    // a folder made, removed or re-linked since is seen as it is now. Claude Code's own file tools take it at the next
    // message, the engine tools at the next call.
    void setReadableFolders(std::vector<std::string> entries, FileAccessEnv env);
    // The app's own content folders (its examples, its source tree's assets/): closed to every role's Read at each launch
    // (appContentDenials). Applies to the next message.
    void setAppContentFolders(std::vector<std::filesystem::path> folders);
    // What the next launch would pass, and what the engine tools' paths are judged with at each call: the checked folders
    // and the closed places (and the entries refused, with why).
    [[nodiscard]] ReadAccess readAccessNow() const;
    // The delegated roles as the next launch will define them (empty: no delegation), and each one's model by role name.
    // Each role's model, without asking which applications can run (that walks their folders): for a view.
    [[nodiscard]] std::map<std::string, std::string> agentModelsNow() const;
    [[nodiscard]] std::vector<AgentRole> agentRolesNow() const;
    // ADR-2419: where Blender and blender-mcp are, for the art agent's lane. Applies to the next art call (a running
    // server is ended). Without both, or without the macOS sandbox, the art lane is off and `artLaneStatus` says why.
    void setArtLane(ArtLaneConfig config);
    [[nodiscard]] ArtLaneStatus artLaneStatus() const;
    [[nodiscard]] ArtLane& artLane() { return *artLane_; }
    // The delegations the current iteration made so far, from the stream (empty without one).
    [[nodiscard]] std::vector<Delegation> delegations() const { return ledger_->delegations(); }
    // ADR-2450: what each role has spent so far this iteration, in `TaskOutcome::byAgent`'s shape ({toolCalls, tokens{in, out,
    // cached}, seconds} per role; "avgen" always present, with `orchestratorSeconds`). Null when the iteration has none.
    [[nodiscard]] nlohmann::json liveByAgent(double orchestratorSeconds) const;
    // True when there is a `claude` to run, an account folder to run it in and a relay for it to start.
    [[nodiscard]] bool configured() const;
    [[nodiscard]] std::string unconfiguredReason(AssistantKind kind) const;
    // Why not, in a sentence a person can act on. Empty when configured.
    [[nodiscard]] std::string unconfiguredReason() const;

    // ---- the project and its conversation ---------------------------------------------------------
    // The open project's folder (the child's working directory and the only folder it may Read) and the conversation
    // to continue there (the journal's; empty: a new one). A different folder ends the child once no task needs it.
    // Without a folder the plane works in a scratch folder of its own.
    void setProject(std::filesystem::path folder, std::string resumeSession = {}, std::string resumeGemini = {});
    // ADR-3414: the project's folder was renamed or moved: the same project, and the same conversation goes on in it.
    void projectMoved(std::filesystem::path folder);
    // A request runs or is paused; one that only waits for an approval does not count.
    [[nodiscard]] bool taskActive() const;
    // ADR-3082: what changed in the model or effort (the assistant's or an agent's) when a message started a new Claude
    // session with it; each line once, oldest first ("Model: Opus -> Sonnet").
    [[nodiscard]] std::vector<std::string> takeConfigNotices();
    [[nodiscard]] ClaudeConversation conversation() const;
    [[nodiscard]] ClaudeConversation geminiConversation() const;
    // OQ6: what a new session is briefed with when the conversation's transcript is missing or Claude Code refuses to
    // resume it -- Studio's Create installs the journal's (`app::journalPrimer`). Called on the worker; unset: the
    // plane's own history of requests and outcomes this run.
    void setPrimer(std::function<std::string()> primer);
    // The last rate_limit_event per account (the usage meter's source), as Claude Code reported it.
    [[nodiscard]] std::map<std::string, RateLimitInfo> rateLimits() const;
    // The Claude session for the current project (tests; the log). Null before the first message.
    [[nodiscard]] ClaudeSession* claudeSession() { return claude_.get(); }
    [[nodiscard]] GeminiSession* geminiSession() { return gemini_.get(); }

    // ---- the tool surface ----------------------------------------------------------------------
    [[nodiscard]] const ToolRegistry& tools() const { return session_->tools(); }
    [[nodiscard]] api::Session& session() { return *session_; }
    [[nodiscard]] api::EngineHost& host() { return *host_; }
    [[nodiscard]] SnapshotStore& snapshots() { return session_->snapshots(); }
    [[nodiscard]] ToolRunner& runner() { return *runner_; }
    // The undo seam (ADR-101): Studio's history sink, so an iteration is one Cmd+Z.
    void setTransactionSink(TransactionSink* sink);
    [[nodiscard]] TransactionSink& transactionSink() const { return session_->transactionSink(); }

    void setPerformanceSource(PerformanceSource source) { host_->local().setPerformanceSource(std::move(source)); }
    void setRecordingHook(RecordingHook hook) { host_->local().setRecordingHook(std::move(hook)); }
    void setWatchHook(WatchHook hook) { host_->local().setWatchHook(std::move(hook)); }
    void setEvaluationHook(EvaluationHook hook) { host_->local().setEvaluationHook(std::move(hook)); }
    void setProfileHook(ProfileHook hook) { host_->local().setProfileHook(std::move(hook)); }

    // ---- running a task -------------------------------------------------------------------------
    // Submits to the job system and returns immediately. Null when a task is already running (or paused) or there
    // is no job system.
    [[nodiscard]] std::shared_ptr<AgentTask> submit(std::string prompt);
    // C1: with a briefing (the review notes of a revision), set before the task starts so the first turn carries it.
    [[nodiscard]] std::shared_ptr<AgentTask> submit(std::string prompt, std::string briefing);
    // Runs on the calling thread to completion, AwaitingApproval or Paused. **Never from the main thread of a live
    // session**: it waits on the main-thread queue, which the main thread is what services.
    void runTaskBlocking(AgentTask& task);

    // ADR-3272: a message for the request that is running, read by the orchestrator between two of its steps or at once
    // while only its agents work. It is part of that request: one transaction, one undo. Returns its id, whose fate
    // `AgentTask::messages` tells; empty when the running request takes no message (none runs, or it is paused, waits for
    // an approval, is parked for a show, is being stopped or is ending), and then nothing was sent. `briefing` as `submit`'s.
    [[nodiscard]] std::string deliver(std::string text, std::string briefing = {});
    // Whether `deliver` would take one now.
    [[nodiscard]] bool takesMessages() const;

    [[nodiscard]] std::shared_ptr<AgentTask> currentTask() const;
    [[nodiscard]] const std::vector<std::shared_ptr<AgentTask>>& history() const { return history_; }
    void cancelCurrentTask();
    // The person's answer to a task in AwaitingApproval (ADR-757). Main thread only.
    bool approveCurrentTask();
    bool rejectCurrentTask();
    // ADR-765: replaces the waiting proposal with a recording of it, through the same gate.
    bool reviseCurrentProposal(ToolContext::Proposal proposal, std::string note);
    // ADR-770: Modify (revise THAT plan, same id) and Regenerate (the original request again). Both close the waiting
    // task as superseded and send a new message into the same Claude session.
    [[nodiscard]] std::shared_ptr<AgentTask> modifyCurrentTask(std::string followUp);
    [[nodiscard]] std::shared_ptr<AgentTask> regenerateCurrentTask();
    // U-20, a Paused task (plan section 6): resume continues it on the current setup (switch accounts first with
    // `setClaude`), telling the model which tool calls were cut off; stop ends it, keeping its changes (commit) or
    // undoing them (roll back). Main thread. False when the current task is not Paused.
    // U-4, a task Held for a show: resume (after the show ended; false while it still runs) lets its writes through
    // again, and tells the model which were refused if it had already ended its turn; stop works from any hold, keeping
    // what was done or undoing it. A task Held for a decision resumes by `answerDecision`, not by this.
    // Stop also works on a task that is still working: it is asked to end, keeping or undoing, and finishes a little
    // later (watch the task). A proposal awaiting approval is declined. False only with no task, or a finished one.
    bool resumeCurrentTask();
    bool stopCurrentTask(bool keepChanges);
    // ---- U-4: decisions and holds (ADR-2391) ---------------------------------------------------------------------
    // The decision the current task waits on, or empty. Main thread (or any).
    [[nodiscard]] std::optional<Decision> pendingDecision() const;
    // The person's answer: an option id the decision offers. The call it raised completes (or is refused as the person's
    // "no") and the task goes on. False, with `why`, when `id` is not the open decision or the option is not offered.
    bool answerDecision(const std::string& id, const std::string& option, std::string* why = nullptr);
    // Every decision closed, as the journal's records, is passed here (the Create journal appends it). Any thread.
    void setDecisionSink(std::function<void(const DecisionRecord&)> sink);
    // What session.info reports under "assistant": the current task's state and hold, the open decision. Null when no
    // task is current. Installed on the host by the constructor.
    [[nodiscard]] nlohmann::json assistantInfo() const;
    void clearHistory();

    // ---- the frame loop's only obligation --------------------------------------------------------
    // Runs queued tool bodies on the calling thread under a time budget, and ends a child that is idle or whose
    // project or account changed. Once per frame.
    std::size_t pump(double budgetMs = MainThreadQueue::kDefaultBudgetMs);
    void shutdown();

private:
    struct Drive;
    [[nodiscard]] bool resumeHeld(const std::shared_ptr<AgentTask>& task);
    [[nodiscard]] std::shared_ptr<AgentTask> start(std::shared_ptr<AgentTask> task, bool resume);
    void runIteration(AgentTask& task, bool resume);
    void drive(AgentTask& task, Drive& d);
    // The next user message: the words, their briefing and the project as it is now. Empty when `task` was cancelled first.
    [[nodiscard]] std::optional<std::string> compose(AgentTask& task, const std::string& text, const std::string& briefing);
    [[nodiscard]] Result<void> ensureClaude();
    [[nodiscard]] Result<void> ensureGemini();
    void ensureScratchLocked(); // configMutex_ held
    void takeUsage(AssistantKind kind, const std::string& account, const RateLimitInfo& info);
    [[nodiscard]] std::string handoverText(AssistantKind kind);
    void endChildIfDue();
    // ADR-2413: DelegationStarted / DelegationFinished activities for what the ledger has learned since the last call.
    void syncDelegations(AgentTask& task, Drive& d);
    [[nodiscard]] std::string primerText(AssistantKind kind);

    app::JobSystem* jobs_;
    // Declared in this order: the host owns the queue the session marshals onto; the runner is a client of the
    // session; the Claude session's endpoint calls the runner. Destroyed the other way round.
    std::unique_ptr<api::EngineHost> ownedHost_;
    api::EngineHost* host_;
    std::unique_ptr<api::Session> session_;
    // ADR-2413: what the stream says about the subagents; fed by the Claude session's reader, read by the runner.
    std::shared_ptr<DelegationLedger> ledger_ = std::make_shared<DelegationLedger>();
    // ADR-2419: the art agent's Blender lane; the runner runs `blender.*` calls on it.
    std::shared_ptr<ArtLane> artLane_ = std::make_shared<ArtLane>();
    std::unique_ptr<ToolRunner> runner_;

    mutable std::mutex configMutex_; // setup_, relay_, project_, resume_, configNotices_
    ClaudeSetup setup_;
    AssistantKind assistant_ = AssistantKind::Claude; // and the Gemini side of what is below
    GeminiSetup geminiSetup_;
    std::optional<std::filesystem::path> geminiProject_;
    std::string resumeGemini_;
    std::function<std::string(AssistantKind)> handover_;
    std::vector<std::string> configNotices_;
    std::filesystem::path relay_;
    std::filesystem::path pluginDir_; // ADR-2452
    std::vector<std::string> relayArguments_{"mcp", "--attach"};
    std::filesystem::path project_;
    std::vector<std::filesystem::path> formerFolders_; // project_'s, before it was renamed or moved
    std::filesystem::path scratch_;
    std::string resume_;
    std::chrono::milliseconds idleClose_{std::chrono::minutes{10}};
    std::function<std::string()> primer_;
    bool agentMayChangeProject_ = false;
    AgentPlan agentPlan_;
    [[nodiscard]] ReadAccess readAccessLocked() const; // configMutex_ held
    std::vector<std::string> readableEntries_;        // ADR-3085
    FileAccessEnv fileAccessEnv_ = currentFileAccessEnv({});
    std::vector<std::filesystem::path> appContent_;   // setAppContentFolders

    std::mutex claudeMutex_; // claude_: the worker drives it, the main thread may end it between tasks
    std::unique_ptr<ClaudeSession> claude_;
    std::unique_ptr<GeminiSession> gemini_; // as claude_

    mutable std::mutex taskMutex_; // current_, history_, conversation_, rateLimits_
    std::shared_ptr<AgentTask> current_;
    std::vector<std::shared_ptr<AgentTask>> history_;
    ClaudeConversation conversation_;
    ClaudeConversation geminiConversation_;
    std::map<std::string, RateLimitInfo> rateLimits_;
    // The drive of the current task while it is between jobs (Paused). One task at a time, so at most one.
    mutable std::mutex driveMutex_;
    std::map<const AgentTask*, std::shared_ptr<Drive>> drives_;
    // Job bodies still inside this plane. A task is `finished()` before its job body has left runIteration (which
    // still takes driveMutex_ to erase the drive), so shutdown waits on this, not on the task, before members go.
    std::atomic<int> bodiesInside_{0};
};

} // namespace avgen::ai
