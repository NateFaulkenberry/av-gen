#include "ai/delegation.hpp"

#include <algorithm>

namespace avgen::ai {

const char* delegationStateName(Delegation::State state) {
    switch (state) {
    case Delegation::State::Running: return "running";
    case Delegation::State::Completed: return "completed";
    case Delegation::State::Failed: return "failed";
    case Delegation::State::Stopped: return "stopped";
    }
    return "running";
}

nlohmann::json Delegation::toJson() const {
    return nlohmann::json{{"id", id},
                          {"role", role},
                          {"description", description},
                          {"state", delegationStateName(state)},
                          {"startedAt", startedAt},
                          {"endedAt", state == State::Running ? nlohmann::json(nullptr) : nlohmann::json(endedAt)},
                          {"toolCalls", toolCalls},
                          {"tokens", tokens},
                          {"rateLimited", rateLimited},
                          {"summary", summary},
                          {"produced", produced.is_array() ? produced : nlohmann::json::array()}};
}

double DelegationLedger::nowLocked() const {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - epoch_).count();
}

double DelegationLedger::now() const {
    const std::lock_guard lock(mutex_);
    return nowLocked();
}

void DelegationLedger::reset() {
    {
        const std::lock_guard lock(mutex_);
        epoch_ = std::chrono::steady_clock::now();
        delegations_.clear();
        parentOf_.clear();
        messages_.clear();
        calls_.clear();
        before_ = written_;
        mainWritten_.clear();
        list_.clear();
        listed_.clear();
    }
    changed_.notify_all();
}

Delegation* DelegationLedger::findLocked(const std::string& id) {
    for (Delegation& d : delegations_) {
        if (d.id == id) {
            return &d;
        }
    }
    return nullptr;
}

Delegation* DelegationLedger::ofTaskLocked(const StreamEvent& e) {
    if (!e.taskToolUseId.empty()) {
        return findLocked(e.taskToolUseId);
    }
    if (!e.taskId.empty()) {
        for (Delegation& d : delegations_) {
            if (d.taskId == e.taskId) {
                return &d;
            }
        }
    }
    return nullptr;
}

namespace {

bool isAgentTool(const std::string& name) { return name == "Agent" || name == "Task"; }

void finish(Delegation& d, Delegation::State state, double at) {
    if (d.state == Delegation::State::Running) {
        d.state = state;
        d.endedAt = at;
    }
}

} // namespace

void DelegationLedger::observe(const StreamEvent& e) {
    {
        const std::lock_guard lock(mutex_);
        switch (e.kind) {
        case StreamKind::Assistant: {
            // The per-message usage, keyed by the message id and the role of whoever said it. A message's content
            // blocks arrive as several lines carrying the same usage, so the last one overwrites.
            const Delegation* owner = e.parentToolUseId.empty() ? nullptr : findLocked(e.parentToolUseId);
            const std::string role = e.parentToolUseId.empty() ? std::string(kOrchestratorRole)
                                     : owner != nullptr        ? owner->role
                                                               : std::string("unknown");
            if (!e.messageId.empty()) {
                messages_[e.messageId] = Message{role, e.messageModel, e.messageUsage};
                if (role == kOrchestratorRole) {
                    mainModel_ = e.messageModel;
                }
            }
            if (e.error == "rate_limit" && !e.parentToolUseId.empty()) { // ADR-3272: how an agent in the background says it
                if (Delegation* d = findLocked(e.parentToolUseId); d != nullptr) {
                    d->rateLimited = true;
                    d->endedByLimit = true;
                }
            }
            for (const StreamToolUse& use : e.toolUses) {
                if (e.parentToolUseId.empty() && isAgentTool(use.name)) {
                    if (findLocked(use.id) == nullptr) {
                        Delegation d;
                        d.id = use.id;
                        d.role = use.input.value("subagent_type", std::string{});
                        d.description = use.input.value("description", std::string{});
                        d.startedAt = nowLocked();
                        delegations_.push_back(std::move(d));
                    }
                } else if (!e.parentToolUseId.empty()) {
                    parentOf_[use.id] = e.parentToolUseId; // depth 1 only: a subagent cannot spawn (the env cap)
                }
            }
            break;
        }
        case StreamKind::ToolResults:
            // The Agent call's own result, on the main thread: the delegation is over, whatever else was said, unless it says
            // the agent was started in the background (ADR-3272).
            for (const StreamToolResult& r : e.toolResults) {
                if (Delegation* d = findLocked(r.toolUseId); d != nullptr) {
                    if (!r.isError && (e.asyncLaunched || d->background)) {
                        d->background = true;
                        if (d->taskId.empty()) {
                            d->taskId = e.asyncAgentId;
                        }
                        continue;
                    }
                    finish(*d, r.isError ? Delegation::State::Failed : Delegation::State::Completed, nowLocked());
                }
            }
            break;
        case StreamKind::Task: {
            if (e.subtype == "task_started") {
                if (!e.taskType.empty() && e.taskType != "local_agent") {
                    break; // some other task of Claude Code's: no agent
                }
                Delegation* d = findLocked(e.taskToolUseId);
                if (d == nullptr && !e.taskToolUseId.empty()) {
                    Delegation fresh;
                    fresh.id = e.taskToolUseId;
                    fresh.startedAt = nowLocked();
                    delegations_.push_back(std::move(fresh));
                    d = &delegations_.back();
                }
                if (d != nullptr) {
                    if (!e.taskAgent.empty()) {
                        d->role = e.taskAgent;
                    }
                    if (!e.taskDescription.empty()) {
                        d->description = e.taskDescription;
                    }
                    d->taskId = e.taskId;
                    d->runId = e.taskRunId;
                    d->background = d->background || e.taskBackground;
                    if (std::find(list_.begin(), list_.end(), e.taskId) != list_.end()) {
                        listed_.insert(d->id); // the list can come first
                    }
                }
            } else if (e.subtype == "task_notification") {
                // One that has ended keeps what it ended with; a notice for a run this ledger never started is not ours.
                if (Delegation* d = ofTaskLocked(e); d != nullptr && d->state == Delegation::State::Running &&
                                                     (d->runId.empty() || e.taskRunId.empty() || d->runId == e.taskRunId)) {
                    d->tokens = e.taskTotalTokens;
                    d->summary = e.taskSummary;
                    finish(*d,
                           e.taskStatus == "completed" ? Delegation::State::Completed
                           : e.taskStatus == "stopped" ? Delegation::State::Stopped
                                                       : Delegation::State::Failed,
                           nowLocked());
                }
            } else if (e.subtype == "tool_progress" && e.subagentRateLimited) {
                if (Delegation* d = findLocked(e.parentToolUseId); d != nullptr) {
                    d->rateLimited = true;
                }
            }
            break;
        }
        case StreamKind::BackgroundTasks:
            list_ = e.runningTasks;
            // ADR-3272: an agent that was in the list of running ones and is not any more has ended, whatever became of its notice.
            for (Delegation& d : delegations_) {
                if (!d.background || d.taskId.empty() || d.state != Delegation::State::Running) {
                    continue;
                }
                if (std::find(e.runningTasks.begin(), e.runningTasks.end(), d.taskId) != e.runningTasks.end()) {
                    listed_.insert(d.id);
                } else if (listed_.contains(d.id)) {
                    finish(d, Delegation::State::Stopped, nowLocked());
                }
            }
            break;
        case StreamKind::Result:
            countResultLocked(e);
            break;
        default: break;
        }
    }
    changed_.notify_all();
}

void DelegationLedger::noteCall(const std::string& role, const std::string& delegation) {
    const std::lock_guard lock(mutex_);
    ++calls_[role];
    if (!delegation.empty()) {
        if (Delegation* d = findLocked(delegation); d != nullptr) {
            ++d->toolCalls;
        }
    }
}

void DelegationLedger::noteProduced(const std::string& delegation, const nlohmann::json& files) {
    if (delegation.empty() || !files.is_array() || files.empty()) {
        return;
    }
    const std::lock_guard lock(mutex_);
    Delegation* d = findLocked(delegation);
    if (d == nullptr) {
        return;
    }
    if (!d->produced.is_array()) {
        d->produced = nlohmann::json::array();
    }
    for (const nlohmann::json& f : files) {
        // A file written twice is listed once, as it was last.
        const std::string path = f.value("path", std::string{});
        auto& list = d->produced;
        list.erase(std::remove_if(list.begin(), list.end(),
                                  [&](const nlohmann::json& g) { return g.value("path", std::string{}) == path; }),
                   list.end());
        list.push_back(f);
    }
}

std::string DelegationLedger::resolve(const std::string& role, const std::string& toolUseId,
                                      std::chrono::milliseconds wait) const {
    if (toolUseId.empty() || role.empty() || role == kOrchestratorRole) {
        return {};
    }
    std::unique_lock lock(mutex_);
    const auto known = [&] { return parentOf_.contains(toolUseId); };
    if (!known()) {
        changed_.wait_for(lock, wait, known);
    }
    const auto it = parentOf_.find(toolUseId);
    if (it == parentOf_.end()) {
        return {};
    }
    for (const Delegation& d : delegations_) {
        if (d.id == it->second) {
            // A delegation of another role is not this connection's: a made-up id for someone else's work is dropped.
            return d.role == role ? d.id : std::string{};
        }
    }
    return {};
}

std::vector<Delegation> DelegationLedger::delegations() const {
    const std::lock_guard lock(mutex_);
    return delegations_;
}

std::optional<Delegation> DelegationLedger::find(const std::string& id) const {
    const std::lock_guard lock(mutex_);
    for (const Delegation& d : delegations_) {
        if (d.id == id) {
            return d;
        }
    }
    return std::nullopt;
}

int DelegationLedger::outstanding() const {
    const std::lock_guard lock(mutex_);
    return static_cast<int>(std::count_if(delegations_.begin(), delegations_.end(),
                                          [](const Delegation& d) { return d.state == Delegation::State::Running; }));
}

bool DelegationLedger::anyRateLimited() const {
    const std::lock_guard lock(mutex_);
    return std::any_of(delegations_.begin(), delegations_.end(), [](const Delegation& d) { return d.rateLimited; });
}

std::vector<std::string> DelegationLedger::stopAll() {
    std::vector<std::string> ids;
    {
        const std::lock_guard lock(mutex_);
        for (Delegation& d : delegations_) {
            if (d.state == Delegation::State::Running) {
                finish(d, d.endedByLimit ? Delegation::State::Failed : Delegation::State::Stopped, nowLocked());
                ids.push_back(d.id);
            }
        }
    }
    changed_.notify_all();
    return ids;
}

nlohmann::json tokensJson(const AgentTotals& t) {
    nlohmann::json j{{"in", t.inputTokens}, {"out", t.outputTokens}, {"cached", t.cachedInputTokens}, {"cacheWrite", t.cacheWriteTokens}};
    if (t.outputShared) {
        j["outShared"] = true;
    }
    return j;
}

void DelegationLedger::countResultLocked(const StreamEvent& e) {
    if (e.usage.outputTokens > 0) { // the turn's messages are counted by it from here on
        mainWritten_[mainModel_] += e.usage.outputTokens;
        for (auto& [id, m] : messages_) {
            if (m.role == kOrchestratorRole) {
                m.usage.outputTokens = 0;
            }
        }
    }
    if (e.modelUsage.empty()) {
        return;
    }
    if (e.sessionId != conversation_) {
        conversation_ = e.sessionId;
        before_.clear();
        // The first result Studio hears of this conversation. A model that was given more than this iteration's messages
        // show worked in it before (an earlier run of Studio): what it had written by now, but for the orchestrator's own, is
        // not this iteration's.
        for (const auto& [model, spent] : e.modelUsage) {
            std::uint64_t seen = 0;
            for (const auto& [id, m] : messages_) {
                seen += m.model == model ? m.usage.context() : 0;
            }
            if (spent.context() > seen) {
                const auto own = mainWritten_.find(model);
                before_[model] = spent.outputTokens - std::min(spent.outputTokens, own == mainWritten_.end() ? 0 : own->second);
            }
        }
    }
    written_.clear();
    for (const auto& [model, spent] : e.modelUsage) {
        written_[model] = spent.outputTokens;
    }
}

std::map<std::string, AgentTotals> DelegationLedger::totals() const {
    const std::lock_guard lock(mutex_);
    std::map<std::string, AgentTotals> out;
    struct Said {
        std::uint64_t messages = 0;
        std::uint64_t tokens = 0;
    };
    std::map<std::string, std::map<std::string, Said>> agents; // model -> role -> what its messages said
    for (const auto& [id, m] : messages_) {
        AgentTotals& t = out[m.role];
        t.inputTokens += m.usage.inputTokens;
        t.cachedInputTokens += m.usage.cachedInputTokens;
        t.cacheWriteTokens += m.usage.cacheWriteTokens;
        if (m.role == kOrchestratorRole) {
            t.outputTokens += m.usage.outputTokens;
        } else {
            Said& said = agents[m.model][m.role];
            ++said.messages;
            said.tokens += m.usage.outputTokens;
        }
    }
    const auto of = [](const Output& o, const std::string& model) {
        const auto it = o.find(model);
        return it == o.end() ? std::uint64_t{0} : it->second;
    };
    for (const auto& [model, n] : mainWritten_) {
        out[std::string(kOrchestratorRole)].outputTokens += n;
    }
    // What the agents wrote on a model is what everyone did, less what came before and what the orchestrator wrote.
    for (const auto& [model, roles] : agents) {
        const std::uint64_t others = of(before_, model) + of(mainWritten_, model);
        std::uint64_t left = of(written_, model) - std::min(of(written_, model), others);
        std::uint64_t messages = 0;
        std::uint64_t told = 0;
        for (const auto& [role, said] : roles) {
            messages += said.messages;
            told += said.tokens;
        }
        const bool counted = left > told; // else no result has counted them yet
        for (const auto& [role, said] : roles) {
            const std::uint64_t share = counted ? left * said.messages / messages : said.tokens;
            out[role].outputTokens += share;
            out[role].outputShared = out[role].outputShared || (counted && roles.size() > 1);
            left -= std::min(left, share);
            messages -= said.messages;
        }
    }
    for (const auto& [role, n] : calls_) {
        out[role].toolCalls = n;
    }
    const double nowSeconds = nowLocked();
    for (const Delegation& d : delegations_) {
        out[d.role].seconds += (d.state == Delegation::State::Running ? nowSeconds : d.endedAt) - d.startedAt;
    }
    return out;
}

} // namespace avgen::ai
