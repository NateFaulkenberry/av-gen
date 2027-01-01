#pragma once

// An assistant task, as the UI reads it (ADR-094; U-20).
//
// A task is one request the person made: one Create iteration. Since U-20 the model's loop is Claude Code's (a
// `claude -p` child, ai/claude_session), the tool calls run through Studio's ToolRunner (ai/tool_runner), and the
// ControlPlane drives the iteration between them. What the UI sees is unchanged: a state, a stream of structured
// activities, and an outcome -- never the model's private reasoning, and never parsed prose (spec section 9).
//
// ## Transactions
//
// One transaction per iteration, opened lazily before the first tool that mutates anything (an inspection costs
// nothing), committed when the request is finished (ai/request_flow), rolled back on Stop or failure. A single tool error does
// not roll anything back: it is information the agent recovers from. A usage limit does not either: the iteration is
// Paused with its transaction still open, and the person decides (resume on another account, keep, or undo).
//
// ## No run caps
//
// ADR-2652: a run has no time, tool-call or turn cap (AV Agent's rule). The person ends a run with Stop; a usage limit
// pauses it. Nothing stops a run on a timer.

#include "ai/assistant_kind.hpp"
#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ai {

// addendum section 15's states, and the Director's approval gate (spec section 19, ADR-757):
//
//   Preparing -> WaitingForModel <-> ExecutingTools -> Validating -> Completed
//                         \                          \-> AwaitingApproval -> Committing -> Completed
//                          \-> Paused (a usage limit, a sign-in)          \-> Rejected
//                          \-> Held (U-4: a decision is asked, or a show is running); back to the state it left
//
// A task whose model proposed a plan (`director.propose_plan`) does not finish: it waits, having changed nothing,
// until the person approves -- the commit then runs on the main thread in one transaction and is verified -- or
// rejects, which changes nothing at all. A Paused task is not finished either: its transaction is open and the
// person resumes it or stops it (ControlPlane::resumeCurrentTask, stopCurrentTask). A Held task (U-4, ADR-2391) is
// not finished either, and is not the same thing: Paused is the account's, Held is the project's -- the engine needs
// the person's answer (`TaskHold::Reason::Decision`) or an audience is watching (`Show`). Calls that write do not run
// while it lasts; the transaction stays open; Stop works.
enum class TaskState : std::uint8_t {
    Idle,
    Preparing,        // gathering context
    WaitingForModel,
    ExecutingTools,
    Validating,       // reading back what changed
    RollingBack,
    AwaitingApproval, // a plan is proposed; nothing has changed; the person decides
    Committing,       // approved: installing and verifying, on the main thread
    Completed,
    Failed,
    Cancelled,
    Rejected,         // the person said no; the project is as it was
    Paused,           // U-20: a usage limit or a needed sign-in; the transaction stays open
    Held,             // U-4: a decision is asked, or a show is running; nothing writes; the transaction stays open
};
[[nodiscard]] const char* taskStateName(TaskState state);
[[nodiscard]] bool taskStateIsTerminal(TaskState state);

// Token counts of the whole request, its agents' included (ADR-3275).
struct Usage {
    std::uint64_t inputTokens = 0;
    std::uint64_t outputTokens = 0;
    std::uint64_t cachedInputTokens = 0; // read from the prompt cache
    std::uint64_t cacheWriteTokens = 0;  // written to it

    Usage& operator+=(const Usage& other);
    [[nodiscard]] nlohmann::json toJson() const;
};

// Why a task is Paused (U-20; the Claude accounts plan, section 6). Error: Claude Code failed or died part-way (ADR-3273).
struct TaskPause {
    enum class Reason : std::uint8_t { UsageLimit, SignIn, Error };
    Reason reason = Reason::UsageLimit;
    std::string account;       // the account that hit it
    std::string message;       // Claude Code's own words ("You've hit your weekly limit · resets 3am ...")
    std::optional<double> resetsAt; // seconds since the epoch, when the stream said
    std::string rateLimitType; // "seven_day", ...
    std::vector<std::string> cutOff; // tool calls refused or cut short by the pause
};
[[nodiscard]] const char* taskPauseReasonName(TaskPause::Reason reason);

enum class ActivityKind : std::uint8_t {
    TaskStarted,
    StateChanged,
    Plan,          // the model's own text before its first tool call
    ModelText,
    ToolStarted,
    ToolProgress,
    ToolCompleted,
    ToolFailed,
    TransactionOpened,
    TransactionCommitted,
    TransactionRolledBack,
    Note,
    TaskFinished,
    Hold,          // U-4: the task was held, or the hold ended; `data` says why
    Decision,      // U-4: a decision was raised or answered; `data` is the decision's record
    DelegationStarted,  // ADR-2413: the orchestrator handed work to an agent; `agent` is its role, `delegation` its id
    PersonMessage,      // ADR-3272: the person wrote while the task runs; `data.message` is its id (AgentTask::messages)
    DelegationFinished, // ADR-2413: that agent ended (`success` false when it failed or was stopped); `data` is its record
};
[[nodiscard]] const char* activityKindName(ActivityKind kind);

// §10: every tool invocation produces a structured record. Not a log line -- a value the UI reads.
struct Activity {
    ActivityKind kind = ActivityKind::Note;
    double timestamp = 0.0; // seconds since the task started
    std::string title;      // "parameter.set", "Planning"
    std::string detail;     // human-readable; a tool's own summary, or an error message
    double durationMs = 0.0;
    bool success = true;
    int iteration = 0;
    float progress = -1.0f; // < 0 when the step cannot measure itself (app::JobStatus's rule)
    // U-20: the agent role whose connection made the call ("avgen"; one MCP server entry per role). Empty for the
    // iteration's own steps.
    std::string agent;
    // ADR-2413: the delegation (the Agent tool_use id) this step belongs to; empty for the orchestrator's own steps and
    // when the stream could not say which one.
    std::string delegation;
    // U-4: structured detail for the kinds that have one (Hold, Decision); null otherwise.
    nlohmann::json data;

    // A tool call's short subject ("fog.color -> 0.8"), set on ToolStarted and ToolCompleted/ToolFailed so the thread
    // can say what a step touched without parsing `detail`. Empty for the iteration's own steps.
    std::string target;
    // The tool changes the project (its annotation), so Stop's "what it had changed" list can name it.
    bool mutates = false;
    // The call asked for a dry run (`dryRun: true` in its arguments): a refusal is the agent checking an edit, not a
    // failure the person needs to see, so the chat shows no error card for it (the step list still does).
    bool dryRun = false;
};

// ---- U-4: decisions and holds (ADR-2391) ---------------------------------------------------------------------------

// What the engine asks the person. Two kinds to start: the dirty-project switch (save, discard or cancel) and a plain
// yes/no (replace a file that exists, allow a destructive tool). The options are the engine's, the labels are words a
// person reads, and `defaultOption` is never a destructive one.
enum class DecisionKind : std::uint8_t { SaveDiscardCancel, YesNo };
[[nodiscard]] const char* decisionKindName(DecisionKind kind);

struct DecisionOption {
    std::string id;     // "save", "discard", "cancel"; "yes", "no"
    std::string label;  // "Save, then continue"
    bool destructive = false; // it throws something away; a UI draws it as such and never defaults to it
};

struct Decision {
    std::string id;     // unique within the run: "<task id>/d<n>"
    DecisionKind kind = DecisionKind::YesNo;
    std::string prompt;
    std::vector<DecisionOption> options;
    std::string defaultOption;
    std::string tool;   // the call that raised it
    // ADR-2450: the role whose connection made that call ("avgen", "engine", "art"): the connection's, never the model's.
    std::string agent;
    nlohmann::json subject = nlohmann::json::object(); // what it is about: file, revisions, path, the arguments
    [[nodiscard]] nlohmann::json toJson() const;
    [[nodiscard]] bool offers(const std::string& option) const;
};

// One decision, once it is closed: the journal's record. `answer` is an option id, or "stopped" / "cancelled" when the
// task ended before the person answered.
struct DecisionRecord {
    Decision decision;
    std::string task;
    std::string answer;
    std::string answeredBy; // "person" | "stop" | "engine"
    bool applied = false;   // the answer's action ran (a save, a discard); false when it was a refusal
    std::string note;       // why not applied, or what happened
    double raisedAt = 0.0;  // seconds since the task started
    double answeredAt = 0.0;
    [[nodiscard]] nlohmann::json toJson() const;
};

// Why a task is Held. Both parts can hold at once (a decision is open when a show starts).
struct TaskHold {
    enum class Reason : std::uint8_t { Decision, Show };
    Reason reason = Reason::Show;
    std::optional<Decision> decision;       // the open one, when `reason` is Decision
    std::vector<std::string> showReasons;   // "output", "share", "performance"
    bool showEnded = false;                 // the show has ended; the task waits for the person to resume it
    std::vector<std::string> refused;       // the writes refused while held, by tool name, in order
    double since = 0.0;                     // seconds since the task started
    [[nodiscard]] nlohmann::json toJson() const;
};
[[nodiscard]] const char* taskHoldReasonName(TaskHold::Reason reason);

struct TaskOutcome {
    bool success = false;
    bool cancelled = false;
    bool rolledBack = false;
    std::string summary;   // the model's closing words, or why it stopped
    std::string error;
    Usage usage;
    int toolCalls = 0;
    int iterations = 0;
    std::string snapshotId; // the rollback point, empty when nothing was mutated
    bool rejected = false;  // the proposal was declined
    // The editor-history state this task's commit produced, 0 when it pushed none (ADR-752). The
    // host undoes the task through its history with it; the AI layer never interprets it.
    std::uint64_t editState = 0;
    std::vector<std::string> changedTargets; // the parameter paths in `affected`, sorted: the flat list
    // U-8 (ADR-2281): the committed transaction's whole `affected` block as the engine reported it -- parameters, nodes,
    // routes, files and `jobs` (the job ids the transaction started). Null when nothing was committed.
    nlohmann::json affected;
    // ADR-2771: what the committed request changed that stays in the project, as `persistentChanges(affected)` lists it
    // ({kind, target, before?, after?, text} each); `summary` ends with the same lines, so a reply cannot leave them
    // out. An empty array when nothing stays (a render, a question).
    nlohmann::json persistentChanges = nlohmann::json::array();
    // ADR-2413: per role ("avgen" = the orchestrator, "engine", "art"): {toolCalls, changedTargets, jobs,
    // tokens {in, out, cached}, seconds}. Copied from the engine's attribution and the stream; the UI computes nothing.
    // Null when the iteration ran without delegation support.
    nlohmann::json byAgent;
    // The delegations the iteration made, in order: {id, role, description, state, startedAt, endedAt, toolCalls, ...}.
    nlohmann::json delegations = nlohmann::json::array();
};

// ADR-3272: a message the person sent while the task runs. Its state is what Claude Code said about it, never what Studio
// did with it.
struct TaskMessage {
    enum class State : std::uint8_t {
        Sending,   // on its way; nothing heard yet
        Delivered, // Claude Code has it, and reads it at the next chance
        Read,      // it is in the conversation
        Returned,  // the task ended or paused first: it was not read, and is the person's again
    };
    std::string id;
    std::string text; // the person's words
    State state = State::Sending;
};
[[nodiscard]] const char* taskMessageStateName(TaskMessage::State state);

// ADR-3471: whose words a request or a message is. Anything but the person's own typing is sent to the assistant behind a
// first line AV Gen writes (`composeUserTurn`), so that it can never be read as one of the program's own "/" commands.
struct TurnSource {
    enum class Kind : std::uint8_t {
        Person,  // typed in Studio: sent as it is, unless it begins with "/" (ADR-3480)
        Program, // another program, approved by the person
        Phone,   // the person, on a paired device
    };
    Kind kind = Kind::Person;
    std::string name; // the program's or the device's, as it calls itself
};

// What the orchestrator said at the end of one of the task's turns, and how many of the person's messages came before it.
struct TaskReply {
    std::string text;
    std::size_t after = 0;
};

// The shared object the worker writes and the UI reads. Everything mutable is behind the mutex or
// atomic, because the two are genuinely on different threads and pretending otherwise is how a UI
// ends up reading a half-written string.
class AgentTask {
public:
    explicit AgentTask(std::string prompt);

    // Moves whenever any task changes (its state, steps, messages, replies, hold, pause, decisions, outcome): what a view
    // keeps of tasks is good while this stands still (ADR-3374). Read it before reading a task.
    [[nodiscard]] static std::uint64_t changes();
    [[nodiscard]] const std::string& id() const { return id_; }
    [[nodiscard]] const std::string& prompt() const { return prompt_; }
    // ADR-770: what the model is told besides the person's words -- for a Modify, the proposal being
    // revised; for a Regenerate, that it is a fresh attempt. Never shown as the request, never the
    // undo's label (that stays the person's own words).
    [[nodiscard]] const std::string& briefing() const { return briefing_; }
    void setBriefing(std::string briefing) {
        briefing_ = std::move(briefing);
        changed();
    }
    // Whose words the prompt is. Set before the task starts.
    [[nodiscard]] const TurnSource& source() const { return source_; }
    void setSource(TurnSource source) {
        source_ = std::move(source);
        changed();
    }
    // ADR-3400: whom it was given to, from its first moment to its last.
    [[nodiscard]] AssistantKind assistant() const { return assistant_.load(std::memory_order_acquire); }
    void setAssistant(AssistantKind kind) {
        assistant_.store(kind, std::memory_order_release);
        changed();
    }
    // The request a chain of Modifies started from: what Regenerate asks again. This task's own
    // prompt unless it was a modification of another.
    [[nodiscard]] const std::string& originalRequest() const { return original_.empty() ? prompt_ : original_; }
    void setOriginalRequest(std::string original) {
        original_ = std::move(original);
        changed();
    }
    // **Acquire**, to pair with the release stores in `finish` and `setState`. A terminal state is
    // a promise that the outcome, the activities and everything the provider recorded are already
    // written -- `finish`'s own comment says a UI "is entitled to assume the outcome is already
    // there" -- and a relaxed load keeps no such promise: it may observe the state and still not
    // observe the writes that came before it. ThreadSanitizer reported eight races on exactly that
    // (2026-09-23), all of them the main thread reading a finished task's data. `finish` stored with
    // release all along; the reading side was the half that was missing.
    [[nodiscard]] TaskState state() const { return state_.load(std::memory_order_acquire); }
    [[nodiscard]] bool finished() const { return taskStateIsTerminal(state()); }
    [[nodiscard]] const CancelToken& cancel() const { return cancel_; }
    void requestCancel() const { cancel_.cancel(); }

    // A copy, deliberately: the UI iterates it for a whole frame while the worker keeps appending.
    [[nodiscard]] std::vector<Activity> activities() const;
    [[nodiscard]] std::size_t activityCount() const;
    // The final report. Empty until the task reaches a terminal state -- read `toolCallsSoFar()`
    // and `activities()` while it is running.
    [[nodiscard]] TaskOutcome outcome() const;
    [[nodiscard]] double elapsedSeconds() const;
    // Live, so the panel can say "4 steps" while the task is still working rather than only
    // afterwards. Atomic because the worker writes it and the UI reads it every frame.
    [[nodiscard]] int toolCallsSoFar() const { return toolCalls_.load(std::memory_order_relaxed); }
    void countToolCall() {
        toolCalls_.fetch_add(1, std::memory_order_relaxed);
        changed();
    }

    // The plan this task proposed, waiting for approval; empty when it proposed none.
    [[nodiscard]] std::optional<ToolContext::Proposal> proposal() const;

    // Worker side.
    void setState(TaskState state);
    void append(Activity activity);
    void finish(TaskOutcome outcome);
    void setProposal(ToolContext::Proposal proposal);
    // The model phase's outcome, kept while the task waits for approval: `finish` would publish a
    // terminal state, which a waiting task is not.
    void holdOutcome(TaskOutcome outcome);
    // U-20 (OQ6): the conversation's transcript could not be used, so this task's Claude session was started afresh and
    // briefed from AV Gen's journal: the earlier context reached the model as a summary, not verbatim.
    [[nodiscard]] bool contextSummarised() const { return summarised_.load(std::memory_order_acquire); }
    void setContextSummarised() {
        summarised_.store(true, std::memory_order_release);
        changed();
    }
    // U-20: why the task is Paused; empty unless it is (or was, until resumed).
    [[nodiscard]] std::optional<TaskPause> pause() const;
    void setPause(std::optional<TaskPause> pause);
    // U-4: why the task is Held; empty unless it is. And the decisions it closed, oldest first.
    [[nodiscard]] std::optional<TaskHold> hold() const;
    void setHold(std::optional<TaskHold> hold);
    [[nodiscard]] std::vector<DecisionRecord> decisions() const;
    void recordDecision(DecisionRecord record);
    // ADR-3272: the person's messages while it ran, in the order sent, and the orchestrator's replies, in the order given (the
    // last is the closing one, once the task is finished).
    [[nodiscard]] std::vector<TaskMessage> messages() const;
    [[nodiscard]] std::vector<TaskReply> replies() const;
    void addMessage(std::string id, std::string text); // and its PersonMessage activity
    // A message only moves forward, and one that was read stays read.
    void setMessageState(const std::string& id, TaskMessage::State state);
    void addReply(std::string text);
    // Whether the orchestrator itself is at work, not only its agents.
    [[nodiscard]] bool turnRunning() const { return turnRunning_.load(std::memory_order_relaxed); }
    void setTurnRunning(bool running) {
        if (turnRunning_.exchange(running, std::memory_order_relaxed) != running) {
            changed();
        }
    }
    // U-4: Stop from a hold may keep what was done (commit) instead of undoing it. Read by the iteration's cancel path.
    [[nodiscard]] bool keepOnStop() const { return keepOnStop_.load(std::memory_order_acquire); }
    void setKeepOnStop(bool keep) {
        keepOnStop_.store(keep, std::memory_order_release);
        changed();
    }

private:
    static void changed(); // called after every change, so a reader that sees the new count sees the change
    std::string id_;
    std::string prompt_;
    std::atomic<TaskState> state_{TaskState::Idle};
    std::atomic<int> toolCalls_{0};
    std::atomic<bool> summarised_{false};
    std::atomic<bool> keepOnStop_{false};
    CancelToken cancel_;
    mutable std::mutex mutex_;
    std::vector<Activity> activities_;
    TaskOutcome outcome_;
    std::string original_;
    std::atomic<AssistantKind> assistant_{AssistantKind::Claude};
    std::string briefing_;
    TurnSource source_;
    std::optional<ToolContext::Proposal> proposal_;
    std::optional<TaskPause> pause_;
    std::optional<TaskHold> hold_;
    std::vector<DecisionRecord> decisions_;
    std::vector<TaskMessage> messages_;
    std::vector<TaskReply> replies_;
    std::atomic<bool> turnRunning_{false};
    nlohmann::json observation_; // ADR-767: the last watch's observation, for the tools that follow it
public:
    [[nodiscard]] nlohmann::json observation() const;
    void setObservation(nlohmann::json observation);
private:
    std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
};

} // namespace avgen::ai
