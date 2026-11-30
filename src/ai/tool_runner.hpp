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
// Calls run one at a time, in arrival order, on the runner's worker. A call that arrives with no iteration open, or
// while the iteration is held (a usage-limit pause), is refused with a structured error the model can read.

#include "ai/agent_task.hpp"
#include "ai/transaction.hpp"
#include "api/attach_call.hpp"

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
    void work();
    void runOne(Pending& pending);
    [[nodiscard]] nlohmann::json invoke(const api::AttachCall& call, AgentTask& task, bool& success,
                                        std::string& summary);
    void openTransaction(AgentTask& task);

    api::Session* session_;
    std::atomic<int> turn_{0};

    mutable std::mutex mutex_;
    mutable std::condition_variable changed_;
    std::deque<Pending> queue_;
    bool running_ = false; // a call is on the worker
    bool stopping_ = false;
    bool held_ = false;
    bool admitted_ = true;
    bool closing_ = false;
    std::shared_ptr<AgentTask> task_;
    TaskLimits limits_;
    std::vector<std::string> cutOff_;
    std::function<void(const std::string&)> budget_;
    bool budgetFired_ = false;

    // The iteration's, touched only by the worker and by `close` once the worker is idle.
    std::string transaction_;
    std::string snapshotId_;
    ChangeLog changes_;
    int toolCalls_ = 0;
    std::chrono::steady_clock::time_point began_ = std::chrono::steady_clock::now();

    std::thread worker_;
};

} // namespace avgen::ai
