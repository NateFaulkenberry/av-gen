#include "ai/agent_task.hpp"

#include <fmt/format.h>

#include <atomic>
#include <chrono>

namespace avgen::ai {
namespace {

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
    }
    return "note";
}

// ---- AgentTask -----------------------------------------------------------------------------------

AgentTask::AgentTask(std::string prompt) : id_(nextTaskId()), prompt_(std::move(prompt)) {}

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
    const std::lock_guard lock(mutex_);
    activities_.push_back(std::move(activity));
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
    const std::lock_guard lock(mutex_);
    observation_ = std::move(observation);
}

void AgentTask::setProposal(ToolContext::Proposal proposal) {
    const std::lock_guard lock(mutex_);
    proposal_ = std::move(proposal);
}

void AgentTask::holdOutcome(TaskOutcome outcome) {
    const std::lock_guard lock(mutex_);
    outcome_ = std::move(outcome);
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
}

std::optional<TaskPause> AgentTask::pause() const {
    const std::lock_guard lock(mutex_);
    return pause_;
}

void AgentTask::setPause(std::optional<TaskPause> pause) {
    const std::lock_guard lock(mutex_);
    pause_ = std::move(pause);
}

const char* taskPauseReasonName(TaskPause::Reason reason) {
    switch (reason) {
    case TaskPause::Reason::UsageLimit: return "usage-limit";
    case TaskPause::Reason::SignIn: return "sign-in";
    }
    return "usage-limit";
}

Usage& Usage::operator+=(const Usage& other) {
    inputTokens += other.inputTokens;
    outputTokens += other.outputTokens;
    cachedInputTokens += other.cachedInputTokens;
    return *this;
}

nlohmann::json Usage::toJson() const {
    return nlohmann::json{{"inputTokens", inputTokens}, {"outputTokens", outputTokens}, {"cachedInputTokens", cachedInputTokens}};
}

} // namespace avgen::ai
