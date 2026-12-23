#include "ai/request_flow.hpp"

#include <algorithm>
#include <utility>

namespace avgen::ai {

RequestFlow::Run* RequestFlow::runOf(const std::string& toolUseId, const std::string& taskId) {
    for (Run& r : runs_) {
        if ((!toolUseId.empty() && r.toolUseId == toolUseId) || (toolUseId.empty() && !taskId.empty() && r.taskId == taskId)) {
            return &r;
        }
    }
    return nullptr;
}

void RequestFlow::end(const Run* run, bool reports) {
    if (reports) {
        owed_.push_back(run->runId.empty() ? run->taskId : run->runId);
    }
    runs_.erase(runs_.begin() + (run - runs_.data()));
}

void RequestFlow::read(const std::string& uuid) {
    if (const auto it = std::find(unread_.begin(), unread_.end(), uuid); it != unread_.end()) {
        news_.read.push_back(uuid);
        unread_.erase(it);
    }
}

void RequestFlow::sent(std::string uuid, Clock::time_point now) {
    unread_.push_back(std::move(uuid));
    lastLine_ = now;
}

void RequestFlow::allRead() {
    news_.read.insert(news_.read.end(), unread_.begin(), unread_.end());
    unread_.clear();
    owed_.clear();
}

RequestFlow::News RequestFlow::takeNews() { return std::exchange(news_, {}); }

void RequestFlow::observe(const StreamEvent& e, Clock::time_point now) {
    lastLine_ = now;
    const auto open = [&] {
        if (!turnOpen_) {
            turnOpen_ = true;
            began_ = true;
            owedAtStart_ = owed_.size();
        }
        idle_ = false;
    };
    switch (e.kind) {
    case StreamKind::Init: open(); break;
    case StreamKind::Assistant:
        if (!e.parentToolUseId.empty()) {
            break;
        }
        open();
        namesMessages_ = namesMessages_ || !e.userMessageUuids.empty();
        for (const std::string& id : e.userMessageUuids) {
            read(id);
        }
        for (const StreamToolUse& use : e.toolUses) {
            if ((use.name == "Agent" || use.name == "Task") && runOf(use.id, {}) == nullptr) {
                runs_.push_back(Run{use.id, {}, {}, false, false});
            }
        }
        break;
    case StreamKind::ToolResults:
        for (const StreamToolResult& r : e.toolResults) {
            Run* run = runOf(r.toolUseId, {});
            if (run == nullptr) {
                continue;
            }
            if (!r.isError && (e.asyncLaunched || run->background)) {
                run->background = true;
                if (run->taskId.empty()) {
                    run->taskId = e.asyncAgentId;
                }
            } else {
                end(run, false); // refused, or the turn waited for it and has its report here
            }
        }
        break;
    case StreamKind::Task:
        if (e.subtype == "task_started") {
            if (!e.taskType.empty() && e.taskType != "local_agent") {
                break;
            }
            Run* run = runOf(e.taskToolUseId, e.taskId);
            if (run == nullptr) {
                runs_.push_back(Run{e.taskToolUseId, {}, {}, false, false});
                run = &runs_.back();
            }
            run->taskId = e.taskId;
            run->runId = e.taskRunId;
            run->listed = run->listed || std::find(list_.begin(), list_.end(), e.taskId) != list_.end();
            run->background = run->background || e.taskBackground;
        } else if (e.subtype == "task_notification") {
            // One that is not known here was lost with an earlier process, or has ended already.
            if (const Run* run = runOf(e.taskToolUseId, e.taskId);
                run != nullptr && run->background && (run->runId.empty() || e.taskRunId.empty() || run->runId == e.taskRunId)) {
                end(run, true);
            }
        }
        break;
    case StreamKind::BackgroundTasks:
        list_ = e.runningTasks;
        for (std::size_t i = 0; i < runs_.size();) {
            Run& run = runs_[i];
            const bool there = std::find(e.runningTasks.begin(), e.runningTasks.end(), run.taskId) != e.runningTasks.end();
            run.listed = run.listed || (there && !run.taskId.empty());
            if (run.background && run.listed && !there) {
                end(&run, false); // it ended and no notice said so
            } else {
                ++i;
            }
        }
        break;
    case StreamKind::UserMessage:
        idle_ = false;
        if (!e.uuid.empty() && std::find(unread_.begin(), unread_.end(), e.uuid) != unread_.end()) {
            namesMessages_ = true;
            read(e.uuid);
        } else if (e.originKind == "task-notification" && !owed_.empty()) {
            const auto it = e.originRunId.empty() ? owed_.begin() : std::find(owed_.begin(), owed_.end(), e.originRunId);
            if (it != owed_.end()) {
                owedAtStart_ -= static_cast<std::size_t>(it - owed_.begin()) < owedAtStart_ ? 1 : 0;
                owed_.erase(it);
            }
        }
        break;
    case StreamKind::MessageState:
        // Not a documented line: it can say that a message arrived, and nothing else is taken from it.
        if (e.messageState == "queued" && std::find(unread_.begin(), unread_.end(), e.uuid) != unread_.end()) {
            news_.delivered.push_back(e.uuid);
        }
        break;
    case StreamKind::SessionState:
        saysState_ = true;
        idle_ = e.idle;
        break;
    case StreamKind::Result: {
        turnOpen_ = false;
        namesMessages_ = namesMessages_ || !e.userMessageUuids.empty();
        for (const std::string& id : e.userMessageUuids) {
            read(id);
        }
        const bool said = e.numTurns > 0 || !e.resultText.empty(); // else: the empty one that follows a resume
        if (!namesMessages_ && e.originKind != "task-notification" && said && !unread_.empty()) {
            read(unread_.front());
        }
        if (e.originKind == "task-notification") {
            if (const auto it = std::find(owed_.begin(), owed_.end(), e.originRunId); it != owed_.end()) {
                owed_.erase(it);
            } else if (e.originRunId.empty() && owedAtStart_ > 0 && said) {
                owed_.erase(owed_.begin());
            }
        } else if (e.originKind.empty()) {
            // It does not say what began the turn: every report there was when it began has been read.
            owed_.erase(owed_.begin(), owed_.begin() + static_cast<std::ptrdiff_t>(std::min(owedAtStart_, owed_.size())));
        }
        owedAtStart_ = 0;
        break;
    }
    default: break;
    }
}

RequestFlow::Status RequestFlow::status(Clock::time_point now) const {
    if (turnOpen_ || !began_) {
        return Status::Turn;
    }
    const auto quiet = now - lastLine_;
    // "Idle" is not said while an agent works. One still here after it has ended, and its end was not told.
    const bool lost = idle_ && quiet >= kIdleWait;
    if ((!lost && std::any_of(runs_.begin(), runs_.end(), [](const Run& r) { return r.background; })) ||
        (!runs_.empty() && quiet < kBlockingWait)) {
        return Status::Agents;
    }
    if (!unread_.empty()) {
        return quiet >= (namesMessages_ ? Clock::duration(kReadWait) : Clock::duration(kUnnamedWait)) ? Status::Quiet
                                                                                                     : Status::Settling;
    }
    if (!owed_.empty()) {
        if (idle_) {
            return quiet >= kIdleWait ? Status::Finished : Status::Settling;
        }
        return quiet >= kReadWait ? Status::Quiet : Status::Settling;
    }
    return idle_ || !saysState_ || quiet >= kIdleWait ? Status::Finished : Status::Settling;
}

} // namespace avgen::ai
