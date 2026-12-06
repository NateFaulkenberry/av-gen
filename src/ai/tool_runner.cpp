#include "ai/tool_runner.hpp"

#include "ai/director_tools.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "core/log.hpp"
#include "directing/compiler.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <chrono>

namespace avgen::ai {
using nlohmann::json;

namespace {

json envelopeOf(const ToolResult& r) {
    api::CallResult c;
    c.success = r.success;
    c.result = r.success ? r.value : json::object();
    c.summary = r.summary;
    c.error = r.error;
    return c.toWire();
}

json refusal(ToolErrorCode code, std::string message, std::string recovery = {}) {
    return api::CallResult::refused(ToolError{code, std::move(message), std::move(recovery), nullptr}).toWire();
}

} // namespace

ToolRunner::ToolRunner(api::Session& session) : session_(&session) {
    worker_ = std::thread([this] { work(); });
}

ToolRunner::~ToolRunner() {
    std::deque<Pending> left;
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
        left.swap(queue_);
    }
    changed_.notify_all();
    for (Pending& p : left) {
        p.reply(refusal(ToolErrorCode::Cancelled, "the assistant is shutting down"));
    }
    if (worker_.joinable()) {
        worker_.join();
    }
}

api::AttachCallHook ToolRunner::hook() {
    return [this](const api::AttachCall& call, api::AttachReply reply) {
        {
            const std::lock_guard lock(mutex_);
            if (!stopping_) {
                queue_.push_back(Pending{call, std::move(reply)});
                changed_.notify_all();
                return;
            }
        }
        reply(refusal(ToolErrorCode::Cancelled, "the assistant is shutting down"));
    };
}

void ToolRunner::begin(std::shared_ptr<AgentTask> task, TaskLimits limits) {
    const std::lock_guard lock(mutex_);
    task_ = std::move(task);
    limits_ = limits;
    held_ = false;
    admitted_ = true;
    closing_ = false;
    budgetFired_ = false;
    cutOff_.clear();
    transaction_.clear();
    snapshotId_.clear();
    changes_.clear();
    toolCalls_ = 0;
    turn_.store(0, std::memory_order_relaxed);
    began_ = std::chrono::steady_clock::now();
}

void ToolRunner::expectInit() {
    const std::lock_guard lock(mutex_);
    admitted_ = false;
}

void ToolRunner::admit() {
    {
        const std::lock_guard lock(mutex_);
        admitted_ = true;
    }
    changed_.notify_all();
}

void ToolRunner::hold() {
    const std::lock_guard lock(mutex_);
    held_ = true;
}

void ToolRunner::release() {
    const std::lock_guard lock(mutex_);
    held_ = false;
}

std::vector<std::string> ToolRunner::takeCutOff() {
    const std::lock_guard lock(mutex_);
    std::vector<std::string> out;
    out.swap(cutOff_);
    return out;
}

bool ToolRunner::idle() const {
    const std::lock_guard lock(mutex_);
    return queue_.empty() && !running_;
}

bool ToolRunner::waitIdle(std::chrono::milliseconds timeout) const {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, timeout, [&] { return queue_.empty() && !running_; });
}

bool ToolRunner::transactionOpen() const {
    const std::lock_guard lock(mutex_);
    return !transaction_.empty();
}

int ToolRunner::toolCalls() const {
    const std::lock_guard lock(mutex_);
    return toolCalls_;
}

void ToolRunner::setBudgetHandler(std::function<void(const std::string&)> handler) {
    const std::lock_guard lock(mutex_);
    budget_ = std::move(handler);
}

void ToolRunner::work() {
    for (;;) {
        Pending pending;
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [&] {
                return stopping_ || (!queue_.empty() && (admitted_ || closing_ || task_ == nullptr));
            });
            if (stopping_) {
                return;
            }
            pending = std::move(queue_.front());
            queue_.pop_front();
            running_ = true;
        }
        runOne(pending);
        {
            const std::lock_guard lock(mutex_);
            running_ = false;
        }
        changed_.notify_all();
    }
}

void ToolRunner::runOne(Pending& pending) {
    const api::AttachCall& call = pending.call;
    std::shared_ptr<AgentTask> task;
    std::function<void(const std::string&)> budget;
    std::string refusedWhy;
    {
        std::unique_lock lock(mutex_);
        task = task_;
        if (task == nullptr || task->finished() || closing_) {
            refusedWhy = "none";
        } else if (task->cancel().cancelled()) {
            refusedWhy = "cancelled";
        } else if (held_) {
            cutOff_.push_back(call.tool);
            refusedWhy = "held";
        } else if (toolCalls_ >= limits_.maxToolCalls) {
            refusedWhy = "tool";
        } else if (std::chrono::duration<double>(std::chrono::steady_clock::now() - began_).count() > limits_.maxSeconds) {
            refusedWhy = "time";
        }
        if ((refusedWhy == "tool" || refusedWhy == "time") && !budgetFired_) {
            budgetFired_ = true;
            budget = budget_;
        } else if (refusedWhy == "tool" || refusedWhy == "time") {
            refusedWhy += "-again";
        }
    }
    if (refusedWhy == "none") {
        pending.reply(refusal(ToolErrorCode::FailedPrecondition, "no request is running in AV Gen Studio",
                              "wait for the person's next request"));
        return;
    }
    if (refusedWhy == "cancelled") {
        pending.reply(refusal(ToolErrorCode::Cancelled, "the person stopped this request", "stop"));
        return;
    }
    if (refusedWhy == "held") {
        pending.reply(refusal(ToolErrorCode::Busy, "the request is paused: the Claude account reached its usage limit",
                              "stop; the request resumes when the person continues it"));
        return;
    }
    if (refusedWhy.starts_with("tool") || refusedWhy.starts_with("time")) {
        const bool tool = refusedWhy.starts_with("tool");
        if (budget) {
            Activity a;
            a.kind = ActivityKind::Note;
            a.title = tool ? "Tool budget reached" : "Time budget reached";
            a.detail = tool ? fmt::format("stopped after {} calls", limits_.maxToolCalls)
                            : fmt::format("stopped after {:.0f}s", limits_.maxSeconds);
            a.success = false;
            a.agent = call.role;
            task->append(std::move(a));
            budget(tool ? "tool" : "time");
        }
        pending.reply(refusal(ToolErrorCode::Busy,
                              tool ? "this request's tool-call budget is spent" : "this request's time budget is spent",
                              "stop calling tools and say what was done"));
        return;
    }

    const Tool* definition = session_->tools().find(call.tool);
    if (definition != nullptr && definition->definition.annotations.mutatesProject) {
        openTransaction(*task);
    }
    task->setState(TaskState::ExecutingTools);
    {
        Activity a;
        a.kind = ActivityKind::ToolStarted;
        a.title = call.tool;
        a.detail = definition != nullptr ? definition->definition.title : "unknown tool";
        a.iteration = turn_.load(std::memory_order_relaxed);
        a.agent = call.role;
        task->append(std::move(a));
    }
    const auto began = std::chrono::steady_clock::now();
    bool success = false;
    std::string summary;
    json envelope = invoke(call, *task, success, summary);
    const double durationMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    {
        const std::lock_guard lock(mutex_);
        ++toolCalls_;
    }
    task->countToolCall();
    {
        Activity a;
        a.kind = success ? ActivityKind::ToolCompleted : ActivityKind::ToolFailed;
        a.title = call.tool;
        a.detail = summary;
        a.durationMs = durationMs;
        a.success = success;
        a.iteration = turn_.load(std::memory_order_relaxed);
        a.agent = call.role;
        task->append(std::move(a));
    }
    if (!task->finished() && task->state() == TaskState::ExecutingTools) {
        task->setState(TaskState::WaitingForModel);
    }
    pending.reply(std::move(envelope));
}

void ToolRunner::openTransaction(AgentTask& task) {
    if (!transaction_.empty()) {
        return;
    }
    api::CallOptions options;
    options.cancel = task.cancel();
    const api::CallResult begun = session_->call("transaction.begin", json{{"label", task.prompt()}}, options);
    if (!begun.success) {
        // Cancelled, or the session has no way to roll back: the iteration runs without one, as it always has.
        if (begun.error && begun.error->code != ToolErrorCode::Cancelled) {
            log::warn("ai: {} runs without a transaction: {}", task.id(), begun.summary);
        }
        return;
    }
    const std::string id = begun.result.at("id").get<std::string>();
    std::string point;
    if (const auto p = begun.result.find("rollbackPoint"); p != begun.result.end() && p->is_string()) {
        point = p->get<std::string>();
    }
    {
        const std::lock_guard lock(mutex_);
        transaction_ = id;
        snapshotId_ = point;
    }
    Activity a;
    a.kind = ActivityKind::TransactionOpened;
    a.title = "Rollback point taken";
    a.detail = begun.result.value("backedBy", std::string{});
    task.append(std::move(a));
}

json ToolRunner::invoke(const api::AttachCall& call, AgentTask& task, bool& success, std::string& summary) {
    const auto finish = [&](ToolResult r) {
        success = r.success;
        summary = r.success ? r.summary : (r.error ? r.error->message : r.summary);
        return envelopeOf(r);
    };
    // The iteration owns its transaction (ADR-2153). A model that tried to open, close or abandon it would take the
    // iteration's rollback away from it. The endpoint never offers these; refused here too.
    if (call.tool.rfind("transaction.", 0) == 0) {
        return finish(ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                          fmt::format("'{}' is not available to the assistant: its request already runs "
                                                      "in one transaction",
                                                      call.tool),
                                          "make the changes; the request commits or rolls them back as one"));
    }
    std::string transaction;
    {
        const std::lock_guard lock(mutex_);
        transaction = transaction_;
    }
    api::CallOptions options;
    options.cancel = task.cancel();
    if (!transaction.empty()) {
        options.transaction = transaction;
    }
    options.irreversible = api::Irreversible::Accept;
    options.onProgress = [&task, &call](float fraction, const std::string& note) {
        Activity a;
        a.kind = ActivityKind::ToolProgress;
        a.title = call.tool;
        a.detail = note;
        a.progress = fraction;
        a.agent = call.role;
        task.append(std::move(a));
    };
    api::CallArtifacts artifacts;
    artifacts.observation = task.observation();
    // Q5: the arguments go as the model wrote them. A lifecycle tool's refusal to discard unsaved work is the
    // engine's default and stays (and the endpoint does not offer the lifecycle tools at all).
    const api::CallResult called = session_->call(call.tool, call.arguments, options, &artifacts);
    if (!called.success && called.error && called.error->code == ToolErrorCode::Cancelled) {
        return finish(ToolResult::failure(ToolErrorCode::Cancelled,
                                          fmt::format("'{}' did not run: the request was cancelled or the application "
                                                      "did not service it in time",
                                                      call.tool)));
    }
    {
        const std::lock_guard lock(mutex_);
        for (const ChangeRecord& record : called.changes) {
            changes_.note(record.target, record.detail, record.clamped);
        }
    }
    if (artifacts.proposal) {
        task.setProposal(*artifacts.proposal);
    }
    const auto cancelled = [&] { return task.cancel().cancelled() || call.cancel.cancelled(); };
    const std::shared_ptr<RecordingHandle>& deferred = artifacts.deferredProposal;
    const std::shared_ptr<DeferredResult>& answer = artifacts.deferredResult;
    if (answer) {
        // ADR-767: the tool started work that answers (a watch). Waited for here, off the main thread.
        std::string last;
        while (!answer->done()) {
            if (cancelled()) {
                answer->cancel();
            }
            if (const std::string phase = answer->phase(); phase != last) {
                last = phase;
                Activity a;
                a.kind = ActivityKind::ToolProgress;
                a.title = call.tool;
                a.detail = phase;
                a.agent = call.role;
                task.append(std::move(a));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
        auto value = answer->take();
        if (!value) {
            return finish(ToolResult::failure(ToolErrorCode::Internal, value.error().message));
        }
        // ADR-931: what the answer means for the project (an evaluation is kept), on the main thread.
        (void)session_->onHost([&](app::Engine& engine) { answer->settle(engine, *value); });
        if (value->contains("observation")) {
            task.setObservation((*value)["observation"]);
        }
        if (value->contains("summary") && (*value)["summary"].is_string()) {
            return finish(ToolResult::ok(*value, (*value)["summary"].get<std::string>()));
        }
        const std::size_t count = value->contains("observation") ? (*value)["observation"]["events"].size() : 0;
        return finish(ToolResult::ok(*value, fmt::format("{} event(s) observed", count)));
    }
    if (deferred) {
        // ADR-765: the tool started a recording. Waited for HERE, on the runner's worker, so the main thread keeps
        // pumping frames; its phases are the tool's progress.
        std::string last;
        while (!deferred->done()) {
            if (cancelled()) {
                deferred->cancel();
            }
            if (const std::string phase = deferred->phase(); phase != last) {
                last = phase;
                Activity a;
                a.kind = ActivityKind::ToolProgress;
                a.title = call.tool;
                a.detail = phase;
                a.agent = call.role;
                task.append(std::move(a));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
        auto plan = deferred->take();
        if (!plan) {
            return finish(ToolResult::failure(ToolErrorCode::Internal, "recording failed: " + plan.error().message));
        }
        std::optional<Result<ToolContext::Proposal>> proposed;
        (void)session_->onHost([&](app::Engine& engine) { proposed = proposalFor(engine, *plan); });
        if (!proposed || !*proposed) {
            return finish(ToolResult::failure(ToolErrorCode::Internal,
                                              proposed ? "the recording cannot be proposed: " + proposed->error().message
                                                       : std::string("the recording could not be proposed")));
        }
        task.setProposal(**proposed);
        json out{{"recorded", true}, {"planId", (*proposed)->planId}, {"tier", plan->toJson()["tier"]},
                 {"diff", (*proposed)->diff}};
        return finish(ToolResult::ok(out, fmt::format("recorded '{}'; proposed for approval", (*proposed)->planId)));
    }
    success = called.success;
    summary = called.success ? called.summary : (called.error ? called.error->message : called.summary);
    return called.toWire();
}

void ToolRunner::close(bool commit, TaskOutcome& outcome, const std::string& why) {
    std::shared_ptr<AgentTask> task;
    {
        const std::lock_guard lock(mutex_);
        task = task_;
        closing_ = true; // a call still queued is refused, not run
    }
    changed_.notify_all();
    if (!waitIdle(std::chrono::seconds{10}) && task != nullptr) {
        // A call that will not end: cancel it, so the transaction is closed by this thread alone.
        task->requestCancel();
        (void)waitIdle(std::chrono::seconds{35});
    }
    std::string transaction;
    {
        const std::lock_guard lock(mutex_);
        transaction = transaction_;
        transaction_.clear();
        outcome.toolCalls = toolCalls_;
        outcome.snapshotId = snapshotId_;
        task_.reset();
        held_ = false;
    }
    if (transaction.empty()) {
        return;
    }
    // On the host thread through the session, with a FRESH cancel token: a cancelled iteration is exactly the one
    // whose rollback must still run.
    const api::CallResult closed =
        session_->call(commit ? "transaction.commit" : "transaction.rollback", json{{"id", transaction}});
    if (!closed.success) {
        log::warn("ai: could not {} the iteration's transaction: {}", commit ? "commit" : "roll back", closed.summary);
        return;
    }
    if (!commit) {
        outcome.rolledBack = true;
        if (task != nullptr) {
            Activity a;
            a.kind = ActivityKind::TransactionRolledBack;
            a.title = "Rolled back";
            a.detail = why;
            a.success = false;
            task->append(std::move(a));
        }
        return;
    }
    const json& committed = closed.result;
    if (committed.is_object()) {
        // ADR-2174: every parameter path the iteration moved, added or removed.
        if (const auto a = committed.find("affected"); a != committed.end() && a->is_object()) {
            // U-8: the whole block (nodes, routes, files and job ids too), not only the parameter paths.
            outcome.affected = *a;
            if (a->contains("parameters")) {
                for (const char* kind : {"changed", "added", "removed"}) {
                    for (const auto& path : (*a)["parameters"].value(kind, json::array())) {
                        outcome.changedTargets.push_back(path.get<std::string>());
                    }
                }
                std::sort(outcome.changedTargets.begin(), outcome.changedTargets.end());
            }
        }
        outcome.editState = committed.value("editState", std::uint64_t{0});
    }
    if (task != nullptr) {
        Activity a;
        a.kind = ActivityKind::TransactionCommitted;
        a.title = "Committed";
        a.detail = fmt::format("{} parameter value(s) changed across {} tool call(s)", outcome.changedTargets.size(),
                               outcome.toolCalls);
        task->append(std::move(a));
    }
}

bool ToolRunner::approve(AgentTask& task) {
    if (task.state() != TaskState::AwaitingApproval) {
        return false;
    }
    const std::optional<ToolContext::Proposal> proposal = task.proposal();
    TaskOutcome outcome = task.outcome();
    task.setState(TaskState::Committing);
    // One transaction: the history sink makes the install one undo, labelled with the request; the snapshot
    // underneath makes a failed commit leave nothing behind. The session's own, opened and closed here on the host
    // thread (the calls run inline).
    std::string transaction;
    if (const api::CallResult begun = session_->call("transaction.begin", json{{"label", task.prompt()}}); begun.success) {
        transaction = begun.result.at("id").get<std::string>();
    }
    std::optional<Result<CommitReport>> committed;
    if (!session_->onHost([&](app::Engine& engine) {
            committed = proposal ? commitProposal(engine, *proposal)
                                 : Result<CommitReport>(std::unexpected(Error{"there is no proposal to approve"}));
        })) {
        committed = Result<CommitReport>(std::unexpected(Error{"the application did not service the approval"}));
    }
    Activity a;
    a.kind = *committed ? ActivityKind::TransactionCommitted : ActivityKind::TransactionRolledBack;
    if (!*committed) {
        if (!transaction.empty()) {
            (void)session_->call("transaction.rollback", json{{"id", transaction}});
            outcome.rolledBack = true;
        }
        outcome.success = false;
        outcome.error = committed->error().message;
        a.title = "Not applied";
        a.detail = outcome.error;
        a.success = false;
        task.append(std::move(a));
        task.finish(std::move(outcome));
        return true;
    }
    if (!transaction.empty()) {
        const api::CallResult closed = session_->call("transaction.commit", json{{"id", transaction}});
        if (closed.success) {
            outcome.editState = closed.result.value("editState", std::uint64_t{0});
        }
    }
    outcome.success = true;
    outcome.error.clear();
    a.title = "Applied";
    a.detail = fmt::format("plan '{}' revision {}: {} piece(s) of content, verified", (*committed)->planId,
                           (*committed)->revision, (*committed)->produced);
    task.append(std::move(a));
    task.finish(std::move(outcome));
    return true;
}

bool ToolRunner::reject(AgentTask& task, std::string reason) {
    if (task.state() != TaskState::AwaitingApproval) {
        return false;
    }
    TaskOutcome outcome = task.outcome();
    outcome.success = false;
    outcome.rejected = true;
    outcome.error = std::move(reason);
    Activity a;
    a.kind = ActivityKind::TaskFinished;
    a.title = "Rejected";
    a.detail = "nothing was changed";
    task.append(std::move(a));
    task.finish(std::move(outcome));
    return true;
}

} // namespace avgen::ai
