#pragma once

// Studio's tool runner (U-20; the Claude accounts plan, section 2.4): what the old in-process loop did for each tool
// call, moved out of the loop and put behind the attach endpoint's call hook (api/attach_call.hpp). Claude Code runs
// the model's loop; every `tools/call` its relay makes arrives here, on the host thread, and is answered later.
//
// For each call, exactly as `Orchestrator::invoke` did:
//   - `transaction.*` is refused (the runner owns the iteration's transaction; the endpoint never offers them);
//   - the iteration's transaction is opened lazily, on the first call whose tool mutates the project, with
//     `Irreversible::Accept` (an iteration may mix an undoable edit with a save; the transaction says so);
//   - the task's cancel token reaches the call and every wait;
//   - a proposal (`director.propose_plan`) is kept on the task, which then ends at AwaitingApproval;
//   - deferred work (a recording, a watch, an evaluation) is waited for on the runner's own worker, never on the host
//     thread, with its phases as progress, and settled on the host;
//   - the last watch's observation is passed to the tools after it;
//   - one ToolStarted and one ToolCompleted / ToolFailed activity per call, attributed to the connection's role,
//     and the change log merged;
//   - TaskLimits' tool-call cap: a call past it is refused, noted once, and the budget handler told.
// What changed: the transaction closes when the ControlPlane says the iteration ended (`close`: commit on a success
// `result`, roll back on Stop or failure), and a lifecycle tool's `ifDirty` is no longer forced to `discard` (Q5).
//
// The show check is the engine's (ADR-2412, ADR-2418): the assistant's session is under the live policy, which refuses
// a Paused or Never tool with BUSY (`details.field == "policy"`) while a show runs. The runner does not ask the host
// before a write; a policy refusal, or the control plane's per-frame `noteShow`, holds the request.
// Holds (U-4, ADR-2391): a task is Held while a decision is open or a show runs. A call that writes is refused at once
// while either lasts (BUSY, `details.field == "hold"`); reads still run. A call whose refusal is the person's to settle
// (an `ifDirty` or `ifExists` refusal, a destructive tool the transaction cannot undo) is parked on the worker until the
// person answers, with no timeout; the answer is applied and the call completes, or it is refused as the person's "no".
//
// Calls run one at a time, in arrival order, on the runner's worker. A call that arrives with no iteration open, or
// while the iteration is held (a usage-limit pause), is refused with a structured error the model can read.
//
// The art lane (ADR-2419): the art agent's Blender tools (`blender.*`, ai/art_lane) run on a SECOND worker, in arrival
// order, so a three-minute Blender run does not block the engine agent's calls. Everything above applies to both lanes:
// holds, decisions, budgets (one count across both), cancel and attribution. A show that starts while a Blender run is
// going cuts it off (its process group is killed) and the call is refused as held; a Blender tool is refused while a show
// holds the task, read or not. The files a run produced go into its result (`produced[]`) and its delegation's record.

#include "ai/agent_task.hpp"
#include "ai/art_lane.hpp"
#include "ai/delegation.hpp"
#include "ai/transaction.hpp"
#include "api/attach_call.hpp"
#include "api/session.hpp"
#include "api/show_state.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace avgen::api {
class Session;
} // namespace avgen::api

namespace avgen::ai {

class ToolRunner {
public:
    explicit ToolRunner(api::Session& session);
    ~ToolRunner(); // stops the worker; a call still queued is refused
    ToolRunner(const ToolRunner&) = delete;
    ToolRunner& operator=(const ToolRunner&) = delete;

    // The attach endpoint's hook. Host thread; returns at once.
    [[nodiscard]] api::AttachCallHook hook();

    // An iteration starts: calls from now on belong to `task`. Any thread.
    void begin(std::shared_ptr<AgentTask> task, TaskLimits limits);
    // The model's turn, for the activities' `iteration`.
    void setTurn(int turn) { turn_.store(turn, std::memory_order_relaxed); }
    // ADR-2413: the ledger the stream feeds; the runner joins each call's tool_use id to it and counts calls by role, and
    // `close` writes `byAgent` and `delegations` into the outcome from it. Null: no delegation (today's behaviour).
    void setDelegations(std::shared_ptr<DelegationLedger> ledger);
    // ADR-2419: the art lane the `blender.*` calls run on. Null: those calls are refused as unavailable.
    void setArtLane(std::shared_ptr<ArtLane> lane);
    // A new child is starting: calls wait, queued, until `admit` (the ControlPlane has read its init line and accepted
    // the CLI version), so nothing reaches the engine from a child Studio has not vetted. `close` refuses them.
    void expectInit();
    void admit();
    // A usage-limit pause: calls are refused (and listed in `cutOff`) until `release`; the transaction stays open.
    void hold();
    void release();
    // The calls refused or cut short since the last `takeCutOff`, by tool name.
    [[nodiscard]] std::vector<std::string> takeCutOff();
    // Waits until no call is queued or running. True when idle within `timeout`.
    [[nodiscard]] bool waitIdle(std::chrono::milliseconds timeout) const;
    [[nodiscard]] bool idle() const;
    // The iteration ends. Waits (bounded) for a running call, then commits or rolls back the transaction, if one was
    // opened, and writes what it knows into `outcome`: toolCalls, snapshotId, changedTargets, editState, rolledBack.
    // `why` is the rollback activity's detail. Unbinds the task. Any thread, the host thread included.
    void close(bool commit, TaskOutcome& outcome, const std::string& why);
    [[nodiscard]] bool transactionOpen() const;
    [[nodiscard]] int toolCalls() const;
    // ---- U-4: holds and decisions (ADR-2391) -------------------------------------------------------------------
    // The host's show, as the host reports it. Called once per frame by the ControlPlane (host thread) and before every
    // write by the runner itself. A show that starts holds the bound task (a running one, between its calls); one that
    // ends leaves it held, `showEnded`, until `resumeFromShow`. Any thread.
    void noteShow(const api::ShowState& show);
    // A task is bound and could be held (it is running, not paused or waiting for approval).
    [[nodiscard]] bool taskBound() const;
    // The person resumes after a show: clears the hold. False when no show hold is open, or the last observed show is
    // still running (`stillRunning` when the caller read the host's show itself).
    [[nodiscard]] bool resumeFromShow(bool stillRunning);
    // True when a show hold is open and a write was refused under it (the model's turn may end with work undone).
    [[nodiscard]] bool showHeldWithRefusals() const;
    [[nodiscard]] bool showHeld() const;
    // The writes refused since the hold began (or the last `takeRefused`), by tool name.
    [[nodiscard]] std::vector<std::string> takeRefused();
    // The open decision, if any; and the person's answer to it. False when `id` is not the open one, or `option` is not
    // one it offers (`why` says which). Any thread.
    [[nodiscard]] std::optional<Decision> pendingDecision() const;
    [[nodiscard]] bool answerDecision(const std::string& id, const std::string& option, std::string* why = nullptr);
    // The task's holds so far, in seconds: the time budgets do not run while a task waits for a person.
    [[nodiscard]] double heldSeconds() const;
    // Called (on the runner's worker) when a decision closes: the journal's record. Never under a runner lock.
    void setDecisionSink(std::function<void(const DecisionRecord&)> sink);
    // Re-derives the task's state from the holds (after a resume from a pause, say).
    void refreshHold();

    // Called (on the worker) when a cap is reached, once per iteration, with "tool" or "time".
    void setBudgetHandler(std::function<void(const std::string& which)> handler);

    // The person's decision on a task in AwaitingApproval (ADR-757), as Orchestrator::approve/reject did. Host
    // thread: approving installs the plan inside one transaction (one undo) and verifies it, or rolls back.
    bool approve(AgentTask& task);
    bool reject(AgentTask& task, std::string reason = "rejected");

private:
    struct Pending {
        api::AttachCall call;
        api::AttachReply reply;
    };
    void work(bool art);
    void runOne(Pending& pending, bool art);
    [[nodiscard]] nlohmann::json invoke(const api::AttachCall& call, const std::string& delegation, AgentTask& task,
                                        bool& success, std::string& summary);
    // ADR-2419: an art tool, on the art worker.
    [[nodiscard]] nlohmann::json invokeArt(const api::AttachCall& call, const std::string& delegation, AgentTask& task,
                                           bool& success, std::string& summary);
    [[nodiscard]] bool idleLocked() const;
    void openTransaction(AgentTask& task);
    // U-4
    [[nodiscard]] api::CallResult callGated(const api::AttachCall& call, AgentTask& task, api::CallOptions& options,
                                            api::CallArtifacts* artifacts);
    struct Answer {
        std::string option; // an option id, "stopped" or "cancelled"
        std::string by;     // "person" | "stop" | "engine"
        double raisedAt = 0.0;
        double answeredAt = 0.0;
    };
    [[nodiscard]] Answer awaitDecision(AgentTask& task, Decision& decision); // sets decision.id
    void closeDecision(AgentTask& task, const Decision& decision, const Answer& answer, bool applied, std::string note);
    void refreshHoldLocked();
    [[nodiscard]] double heldSecondsLocked() const;
    [[nodiscard]] static bool holdable(TaskState state);
    [[nodiscard]] api::CallResult holdRefusalLocked(const std::string& tool) const;
    [[nodiscard]] api::CallResult holdRefusal(const std::string& tool);
    void checkShowNow(AgentTask& task);

    api::Session* session_;
    std::atomic<int> turn_{0};

    mutable std::mutex mutex_;
    mutable std::condition_variable changed_;
    std::deque<Pending> queue_;
    bool running_ = false; // a call is on the worker
    // ADR-2419: the art lane's queue and worker.
    std::deque<Pending> artQueue_;
    bool artRunning_ = false;
    std::string artTool_;            // the art call running now
    std::atomic<bool> artCut_{false}; // a show cut the running art call off
    std::shared_ptr<ArtLane> artLane_;
    bool stopping_ = false;
    bool held_ = false;
    bool admitted_ = true;
    bool closing_ = false;
    std::shared_ptr<AgentTask> task_;
    std::shared_ptr<DelegationLedger> ledger_;
    TaskLimits limits_;
    std::vector<std::string> cutOff_;
    std::function<void(const std::string&)> budget_;
    bool budgetFired_ = false;

    // U-4 (under `mutex_`)
    bool showHeld_ = false;
    bool showEnded_ = false;
    std::vector<std::string> showReasons_;
    std::vector<std::string> refused_;
    std::optional<Decision> decision_;
    std::optional<std::string> answer_;
    std::string answerBy_;
    int decisionCounter_ = 0;
    double holdSince_ = 0.0;
    double heldTotal_ = 0.0;
    std::optional<std::chrono::steady_clock::time_point> heldClock_;
    std::function<void(const DecisionRecord&)> decisionSink_;

    // The iteration's, touched only by the worker and by `close` once the worker is idle.
    std::string transaction_;
    std::string snapshotId_;
    ChangeLog changes_;
    int toolCalls_ = 0;
    std::chrono::steady_clock::time_point began_ = std::chrono::steady_clock::now();

    std::thread worker_;
    std::thread artWorker_;
};

} // namespace avgen::ai
