#include "ai/agent_task.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <chrono>

namespace avgen::ai {
namespace {

std::atomic<std::uint64_t> gTaskChanges{1};

std::string nextTaskId() {
    static std::atomic<std::uint64_t> counter{1};
    return fmt::format("task-{}", counter.fetch_add(1, std::memory_order_relaxed));
}

} // namespace

const char* taskStateName(TaskState state) {
    switch (state) {
    case TaskState::Idle: return "Idle";
    case TaskState::Preparing: return "Preparing";
    case TaskState::WaitingForModel: return "Thinking";
    case TaskState::ExecutingTools: return "Working";
    case TaskState::Validating: return "Validating";
    case TaskState::RollingBack: return "Rolling back";
    case TaskState::AwaitingApproval: return "Awaiting approval";
    case TaskState::Committing: return "Committing";
    case TaskState::Rejected: return "Rejected";
    case TaskState::Completed: return "Done";
    case TaskState::Failed: return "Failed";
    case TaskState::Cancelled: return "Cancelled";
    case TaskState::Paused: return "Paused";
    case TaskState::Held: return "Held";
    }
    return "Idle";
}

bool taskStateIsTerminal(TaskState state) {
    return state == TaskState::Completed || state == TaskState::Failed ||
           state == TaskState::Cancelled || state == TaskState::Rejected;
}

const char* activityKindName(ActivityKind kind) {
    switch (kind) {
    case ActivityKind::TaskStarted: return "task-started";
    case ActivityKind::StateChanged: return "state";
    case ActivityKind::Plan: return "plan";
    case ActivityKind::ModelText: return "text";
    case ActivityKind::ToolStarted: return "tool-started";
    case ActivityKind::ToolProgress: return "tool-progress";
    case ActivityKind::ToolCompleted: return "tool-completed";
    case ActivityKind::ToolFailed: return "tool-failed";
    case ActivityKind::TransactionOpened: return "transaction-opened";
    case ActivityKind::TransactionCommitted: return "transaction-committed";
    case ActivityKind::TransactionRolledBack: return "transaction-rolled-back";
    case ActivityKind::Note: return "note";
    case ActivityKind::TaskFinished: return "task-finished";
    case ActivityKind::Hold: return "hold";
    case ActivityKind::Decision: return "decision";
    case ActivityKind::PersonMessage: return "person-message";
    case ActivityKind::DelegationStarted: return "delegation-started";
    case ActivityKind::DelegationFinished: return "delegation-finished";
    }
    return "note";
}

// ---- AgentTask -----------------------------------------------------------------------------------

AgentTask::AgentTask(std::string prompt) : id_(nextTaskId()), prompt_(std::move(prompt)) {}

std::uint64_t AgentTask::changes() { return gTaskChanges.load(std::memory_order_acquire); }
void AgentTask::changed() { gTaskChanges.fetch_add(1, std::memory_order_release); }

std::vector<Activity> AgentTask::activities() const {
    const std::lock_guard lock(mutex_);
    return activities_;
}

std::size_t AgentTask::activityCount() const {
    const std::lock_guard lock(mutex_);
    return activities_.size();
}

TaskOutcome AgentTask::outcome() const {
    const std::lock_guard lock(mutex_);
    return outcome_;
}

double AgentTask::elapsedSeconds() const {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
}

void AgentTask::setState(TaskState state) {
    // Release, not relaxed: this path publishes *terminal* states too -- `run` sets `Failed` here
    // when a task cannot start -- and a terminal state stored relaxed synchronises with nothing, so
    // a reader that sees it has no guarantee of seeing why. See `AgentTask::state`.
    state_.store(state, std::memory_order_release);
    Activity activity;
    activity.kind = ActivityKind::StateChanged;
    activity.title = taskStateName(state);
    append(std::move(activity));
}

void AgentTask::append(Activity activity) {
    activity.timestamp = elapsedSeconds();
    {
        const std::lock_guard lock(mutex_);
        activities_.push_back(std::move(activity));
    }
    changed();
}

const char* taskMessageStateName(TaskMessage::State state) {
    switch (state) {
    case TaskMessage::State::Sending: return "sending";
    case TaskMessage::State::Delivered: return "delivered";
    case TaskMessage::State::Read: return "read";
    case TaskMessage::State::Returned: return "returned";
    }
    return "sending";
}

std::vector<TaskMessage> AgentTask::messages() const {
    const std::lock_guard lock(mutex_);
    return messages_;
}

std::vector<TaskReply> AgentTask::replies() const {
    const std::lock_guard lock(mutex_);
    return replies_;
}

void AgentTask::addMessage(std::string id, std::string text) {
    Activity activity;
    activity.kind = ActivityKind::PersonMessage;
    activity.title = "Message";
    activity.detail = text;
    activity.data = nlohmann::json{{"message", id}};
    activity.timestamp = elapsedSeconds();
    {
        const std::lock_guard lock(mutex_);
        messages_.push_back(TaskMessage{std::move(id), std::move(text), TaskMessage::State::Sending});
        activities_.push_back(std::move(activity));
    }
    changed();
}

void AgentTask::setMessageState(const std::string& id, TaskMessage::State state) {
    {
        const std::lock_guard lock(mutex_);
        for (TaskMessage& m : messages_) {
            if (m.id == id && m.state < state && m.state != TaskMessage::State::Read) {
                m.state = state;
            }
        }
    }
    changed();
}

void AgentTask::addReply(std::string text) {
    {
        const std::lock_guard lock(mutex_);
        replies_.push_back(TaskReply{std::move(text), messages_.size()});
    }
    changed();
}

std::optional<ToolContext::Proposal> AgentTask::proposal() const {
    const std::lock_guard lock(mutex_);
    return proposal_;
}

nlohmann::json AgentTask::observation() const {
    const std::lock_guard lock(mutex_);
    return observation_;
}

void AgentTask::setObservation(nlohmann::json observation) {
    {
        const std::lock_guard lock(mutex_);
        observation_ = std::move(observation);
    }
    changed();
}

void AgentTask::setProposal(ToolContext::Proposal proposal) {
    {
        const std::lock_guard lock(mutex_);
        proposal_ = std::move(proposal);
    }
    changed();
}

void AgentTask::holdOutcome(TaskOutcome outcome) {
    {
        const std::lock_guard lock(mutex_);
        outcome_ = std::move(outcome);
    }
    changed();
}

void AgentTask::finish(TaskOutcome outcome) {
    {
        const std::lock_guard lock(mutex_);
        outcome_ = std::move(outcome);
    }
    // The state is set last. A UI that sees a terminal state is entitled to assume the outcome is
    // already there, and the other order would make that assumption wrong on exactly the frames a
    // race is hardest to reproduce.
    state_.store(outcome_.rejected    ? TaskState::Rejected
                 : outcome_.cancelled ? TaskState::Cancelled
                 : outcome_.success   ? TaskState::Completed
                                      : TaskState::Failed,
                 std::memory_order_release);
    changed();
}

std::optional<TaskPause> AgentTask::pause() const {
    const std::lock_guard lock(mutex_);
    return pause_;
}

void AgentTask::setPause(std::optional<TaskPause> pause) {
    {
        const std::lock_guard lock(mutex_);
        pause_ = std::move(pause);
    }
    changed();
}

const char* taskPauseReasonName(TaskPause::Reason reason) {
    switch (reason) {
    case TaskPause::Reason::UsageLimit: return "usage-limit";
    case TaskPause::Reason::SignIn: return "sign-in";
    case TaskPause::Reason::Error: return "error";
    }
    return "usage-limit";
}

std::optional<TaskHold> AgentTask::hold() const {
    const std::lock_guard lock(mutex_);
    return hold_;
}

void AgentTask::setHold(std::optional<TaskHold> hold) {
    {
        const std::lock_guard lock(mutex_);
        hold_ = std::move(hold);
    }
    changed();
}

std::vector<DecisionRecord> AgentTask::decisions() const {
    const std::lock_guard lock(mutex_);
    return decisions_;
}

void AgentTask::recordDecision(DecisionRecord record) {
    {
        const std::lock_guard lock(mutex_);
        decisions_.push_back(std::move(record));
    }
    changed();
}

const char* decisionKindName(DecisionKind kind) {
    switch (kind) {
    case DecisionKind::SaveDiscardCancel: return "save_discard_cancel";
    case DecisionKind::YesNo: return "yes_no";
    }
    return "yes_no";
}

const char* taskHoldReasonName(TaskHold::Reason reason) {
    switch (reason) {
    case TaskHold::Reason::Decision: return "decision";
    case TaskHold::Reason::Show: return "show";
    }
    return "show";
}

bool Decision::offers(const std::string& option) const {
    return std::any_of(options.begin(), options.end(), [&](const DecisionOption& o) { return o.id == option; });
}

nlohmann::json Decision::toJson() const {
    nlohmann::json opts = nlohmann::json::array();
    for (const DecisionOption& o : options) {
        opts.push_back({{"id", o.id}, {"label", o.label}, {"destructive", o.destructive}});
    }
    return nlohmann::json{{"id", id},
                          {"kind", decisionKindName(kind)},
                          {"prompt", prompt},
                          {"options", std::move(opts)},
                          {"default", defaultOption},
                          {"tool", tool},
                          {"agent", agent},
                          {"subject", subject}};
}

nlohmann::json DecisionRecord::toJson() const {
    return nlohmann::json{{"decision", decision.toJson()},
                          {"task", task},
                          {"answer", answer},
                          {"answeredBy", answeredBy},
                          {"applied", applied},
                          {"note", note},
                          {"raisedAt", raisedAt},
                          {"answeredAt", answeredAt}};
}

nlohmann::json TaskHold::toJson() const {
    return nlohmann::json{{"reason", taskHoldReasonName(reason)},
                          {"decision", decision ? decision->toJson() : nlohmann::json(nullptr)},
                          {"show", {{"reasons", showReasons}, {"ended", showEnded}}},
                          {"refused", refused},
                          {"since", since}};
}

Usage& Usage::operator+=(const Usage& other) {
    inputTokens += other.inputTokens;
    outputTokens += other.outputTokens;
    cachedInputTokens += other.cachedInputTokens;
    cacheWriteTokens += other.cacheWriteTokens;
    return *this;
}

nlohmann::json Usage::toJson() const {
    return nlohmann::json{{"inputTokens", inputTokens}, {"outputTokens", outputTokens}, {"cachedInputTokens", cachedInputTokens},
                          {"cacheWriteTokens", cacheWriteTokens}};
}

} // namespace avgen::ai
