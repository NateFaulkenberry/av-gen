#include "ui/workspace/create_logic.hpp"

#include "ai/file_access.hpp"
#include "assets/image.hpp"
#include <cstdio>

#include "ai/agent_roles.hpp"
#include "ai/control_plane.hpp"
#include "ai/delegation.hpp"
#include "api/footage_tools.hpp"
#include "core/log.hpp"
#include "core/project_folder.hpp"
#include "footage/footage.hpp"
#include "seq/timeline_organise.hpp"
#include "ui/edit_history.hpp"
#include "ui/workspace/create_claude.hpp"
#include "ui/workspace/create_decision_logic.hpp"
#include "ui/workspace/create_usage_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cctype>
#include <iterator>
#include <utility>

namespace avgen::ui::workspace {

using session::Gate;
using session::GateState;

// ---- status ------------------------------------------------------------------------------------------------------

IterationStatus statusOf(ai::TaskState state, const ai::TaskOutcome& outcome) {
    switch (state) {
    case ai::TaskState::AwaitingApproval: return IterationStatus::NeedsDecision;
    case ai::TaskState::Completed: return IterationStatus::Done;
    case ai::TaskState::Failed: return IterationStatus::Failed;
    case ai::TaskState::Cancelled: return IterationStatus::Stopped;
    case ai::TaskState::Rejected: return IterationStatus::Declined;
    case ai::TaskState::Paused: return IterationStatus::Paused;
    case ai::TaskState::Held: return IterationStatus::HeldDecision; // U-4; the hold's reason refines it (statusOf(Iteration))
    default: break;
    }
    (void)outcome;
    return IterationStatus::Working;
}

IterationStatus statusFromJournal(const std::optional<app::JournalOutcome>& outcome) {
    if (!outcome) {
        return IterationStatus::NoOutcome;
    }
    if (outcome->state == "completed") return IterationStatus::Done;
    if (outcome->state == "failed") return IterationStatus::Failed;
    if (outcome->state == "cancelled") return IterationStatus::Stopped;
    if (outcome->state == "rejected") return IterationStatus::Declined;
    return IterationStatus::NoOutcome; // a state this build does not know: say so rather than guess
}

std::string_view journalStateName(IterationStatus status) {
    switch (status) {
    case IterationStatus::Done: return "completed";
    case IterationStatus::Failed: return "failed";
    case IterationStatus::Stopped: return "cancelled";
    case IterationStatus::Declined: return "rejected";
    default: return {};
    }
}

std::string_view statusLabel(IterationStatus status, bool rolledBack) {
    switch (status) {
    case IterationStatus::Working: return "Working";
    case IterationStatus::NeedsDecision: return "Needs your decision";
    case IterationStatus::Done: return "Done";
    case IterationStatus::Failed: return rolledBack ? "Failed, rolled back" : "Failed";
    case IterationStatus::Stopped: return rolledBack ? "Stopped, rolled back" : "Stopped";
    case IterationStatus::Declined: return "Declined, nothing changed";
    case IterationStatus::NoOutcome: return "No outcome recorded";
    case IterationStatus::Paused: return "Paused";
    case IterationStatus::HeldDecision: return "Waiting for you";
    case IterationStatus::HeldShow: return "Held while the show runs";
    case IterationStatus::ShowEnded: return "Show ended: Resume?";
    }
    return {};
}

std::string_view agentStateName(IterationStatus status, bool rolledBack) {
    switch (status) {
    case IterationStatus::Working: return "working";
    case IterationStatus::NeedsDecision: return "awaiting decision";
    case IterationStatus::Done: return "done";
    case IterationStatus::Failed: return rolledBack ? "rolled back" : "failed";
    case IterationStatus::Stopped: return rolledBack ? "rolled back" : "cancelled";
    case IterationStatus::Declined: return "cancelled";
    case IterationStatus::NoOutcome: return "failed";
    case IterationStatus::Paused: return "paused";
    case IterationStatus::HeldDecision: return "awaiting decision";
    case IterationStatus::HeldShow:
    case IterationStatus::ShowEnded: return "held";
    }
    return "failed";
}

bool isTerminal(IterationStatus status) {
    return status != IterationStatus::Working && status != IterationStatus::NeedsDecision &&
           status != IterationStatus::Paused && !isHeld(status);
}

bool isHeld(IterationStatus status) {
    return status == IterationStatus::HeldDecision || status == IterationStatus::HeldShow ||
           status == IterationStatus::ShowEnded;
}

std::string personMessageId(std::string_view iteration, std::size_t k) { return fmt::format("{}/p{}", iteration, k); }

std::string orchestratorMessageId(std::string_view iteration) { return fmt::format("{}/o", iteration); }

std::string orchestratorReplyId(std::string_view iteration, std::size_t k) { return fmt::format("{}/o{}", iteration, k); }

std::string agentMessageId(std::string_view iteration, std::string_view toolUseId) {
    return fmt::format("{}/a/{}", iteration, toolUseId);
}

// ---- agents ------------------------------------------------------------------------------------------------------

bool isOrchestratorRole(std::string_view role) {
    return role.empty() || role == "avgen" || role == "orchestrator" || role == "assistant";
}

std::string agentLabel(std::string_view role) {
    if (isOrchestratorRole(role)) {
        return "Orchestrator";
    }
    std::string out(role);
    out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

std::string agentChip(std::string_view role) {
    if (isOrchestratorRole(role)) {
        return "ORCH";
    }
    std::string out(role);
    for (char& c : out) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string agentAuthor(std::string_view role) {
    if (isOrchestratorRole(role)) {
        return "Orchestrator";
    }
    if (role == ai::kReviewerRole) {
        return agentLabel(role); // ADR-3371: a name of its own, as in Settings
    }
    return agentLabel(role) + " agent";
}

std::string activityAgent(const ai::Activity& a) { return isOrchestratorRole(a.agent) ? std::string{} : a.agent; }

namespace {

std::string stateOf(std::string_view s) {
    return app::knownDelegationState(s) ? std::string(s) : std::string("failed");
}

DelegationView viewFromJson(std::string_view iteration, const nlohmann::json& j) {
    DelegationView v;
    v.toolUseId = j.value("id", std::string{});
    v.id = app::delegationJournalId(iteration, v.toolUseId);
    v.agent = j.value("role", std::string{});
    v.description = j.value("description", std::string{});
    v.state = stateOf(j.value("state", std::string("running")));
    v.startedAt = j.contains("startedAt") && j["startedAt"].is_number() ? j["startedAt"].get<double>() : 0.0;
    v.endedAt = j.contains("endedAt") && j["endedAt"].is_number() ? j["endedAt"].get<double>() : 0.0;
    v.toolCalls = j.contains("toolCalls") && j["toolCalls"].is_number_integer() ? j["toolCalls"].get<int>() : 0;
    v.tokens = j.contains("tokens") && j["tokens"].is_number_unsigned() ? j["tokens"].get<std::uint64_t>() : 0;
    v.summary = j.value("summary", std::string{});
    if (const auto p = j.find("produced"); p != j.end() && p->is_array()) {
        for (const nlohmann::json& e : *p) {
            if (e.is_object() && e.contains("path") && e["path"].is_string()) {
                v.produced.push_back({e["path"].get<std::string>(),
                                      e.contains("bytes") && e["bytes"].is_number_unsigned() ? e["bytes"].get<std::uint64_t>() : 0,
                                      e.value("sha256", std::string{})});
            }
        }
    }
    return v;
}

} // namespace

std::vector<DelegationView> delegationViews(const Iteration& it, const std::vector<app::JournalMessage>& agentMessages) {
    std::vector<DelegationView> out;
    if (it.task) {
        if (it.task->finished() && it.task->outcome().delegations.is_array() && !it.task->outcome().delegations.empty()) {
            // The control plane's own list, once it is final.
            for (const nlohmann::json& j : it.task->outcome().delegations) {
                if (j.is_object()) {
                    out.push_back(viewFromJson(it.id, j));
                }
            }
            return out;
        }
        // Running: the activities the plane appended when it first saw each delegation and when it ended. The newest
        // record of an id wins; the calls are counted from the steps themselves.
        const std::vector<ai::Activity> steps = it.task->activities();
        std::map<std::string, std::size_t> at;
        for (const ai::Activity& a : steps) {
            if ((a.kind == ai::ActivityKind::DelegationStarted || a.kind == ai::ActivityKind::DelegationFinished) &&
                a.data.is_object()) {
                DelegationView v = viewFromJson(it.id, a.data);
                if (const auto e = at.find(v.toolUseId); e != at.end()) {
                    out[e->second] = std::move(v);
                } else {
                    at[v.toolUseId] = out.size();
                    out.push_back(std::move(v));
                }
            }
        }
        for (DelegationView& v : out) {
            if (v.running()) {
                v.toolCalls = 0;
                for (const ai::Activity& a : steps) {
                    if (a.kind == ai::ActivityKind::ToolStarted && a.delegation == v.toolUseId) {
                        ++v.toolCalls;
                    }
                }
            }
        }
        return out;
    }
    for (const app::JournalDelegation& d : it.delegations) {
        DelegationView v;
        v.id = d.id;
        v.toolUseId = app::delegationToolUseId(d);
        v.agent = d.agent;
        v.description = d.description;
        v.state = d.state;
        v.startedAt = d.startedAt;
        v.endedAt = d.endedAt;
        v.toolCalls = d.toolCalls;
        v.tokens = d.tokens;
        v.produced = d.produced;
        for (const app::JournalMessage& m : agentMessages) {
            if (m.role == "agent" && m.delegation == d.id) {
                v.summary = m.text;
            }
        }
        out.push_back(std::move(v));
    }
    return out;
}

app::JournalDelegation delegationOf(const DelegationView& v, std::string_view iteration, std::string at) {
    app::JournalDelegation d;
    d.id = v.id;
    d.iteration = std::string(iteration);
    d.agent = v.agent;
    d.description = v.description;
    d.state = v.state;
    d.startedAt = v.startedAt;
    d.endedAt = v.endedAt;
    d.toolCalls = v.toolCalls;
    d.tokens = v.tokens;
    d.produced = v.produced;
    d.at = std::move(at);
    return d;
}

std::string joinMessages(const std::vector<std::string>& messages) {
    std::string out;
    for (const std::string& m : messages) {
        if (m.empty()) {
            continue;
        }
        if (!out.empty()) {
            out += "\n\n";
        }
        out += m;
    }
    return out;
}

app::JournalOutcome outcomeFrom(std::string iterationId, IterationStatus status, const ai::TaskOutcome& o,
                                std::string at) {
    app::JournalOutcome j;
    j.iteration = std::move(iterationId);
    j.state = std::string(journalStateName(status));
    j.summary = o.summary;
    j.error = o.error;
    j.rolledBack = o.rolledBack;
    j.toolCalls = o.toolCalls;
    j.modelTurns = o.iterations;
    j.changedTargets = o.changedTargets;
    j.affected = o.affected;
    j.byAgent = o.byAgent;
    if (const std::uint64_t in = o.usage.inputTokens + o.usage.cacheWriteTokens; in > 0 || o.usage.outputTokens > 0) {
        j.tokensIn = in;
        j.tokensOut = o.usage.outputTokens;
    }
    j.at = std::move(at);
    return j;
}

// ---- the log -----------------------------------------------------------------------------------------------------

void IterationLog::reset(app::JournalState journal, std::string runToken, std::set<std::string> foreign) {
    ++revision_;
    iterations_.clear();
    messages_ = std::move(journal.messages);
    expected_.clear();
    report_ = journal.report;
    runToken_ = std::move(runToken);
    foreign_ = std::move(foreign);
    for (app::JournalIteration& j : journal.iterations) {
        Iteration it;
        it.id = std::move(j.id);
        it.n = j.n;
        it.request = std::move(j.request);
        it.assistant = ai::assistantKindOf(j.assistant);
        it.at = std::move(j.at);
        it.outcome = std::move(j.outcome);
        for (const app::JournalDecision& d : journal.decisions) {
            if (d.iteration == it.id) {
                it.decisions.push_back(d);
            }
        }
        for (const app::JournalDelegation& d : journal.delegations) {
            if (d.iteration == it.id) {
                it.delegations.push_back(d);
            }
        }
        iterations_.push_back(std::move(it));
    }
}

bool IterationLog::addDecision(const app::JournalDecision& decision) {
    for (Iteration& it : iterations_) {
        if (it.id != decision.iteration) {
            continue;
        }
        for (app::JournalDecision& d : it.decisions) {
            if (d.id == decision.id) {
                d = decision;
                ++revision_;
                return true;
            }
        }
        it.decisions.push_back(decision);
        ++revision_;
        return true;
    }
    return false;
}

std::vector<nlohmann::json> IterationLog::sync(const std::vector<std::shared_ptr<ai::AgentTask>>& tasks,
                                               std::string_view at,
                                               std::optional<std::chrono::system_clock::time_point> now) {
    std::vector<nlohmann::json> records;
    for (const std::shared_ptr<ai::AgentTask>& task : tasks) {
        if (task == nullptr || foreign_.contains(task->id())) {
            continue;
        }
        const std::string id = runToken_ + "/" + task->id();
        if (find(id) != nullptr) {
            continue;
        }
        // ADR-2651: conversation turns take no number; the next iteration is numbered after the last one that was work.
        int n = 0;
        for (const Iteration& e : iterations_) {
            if (!isConversation(e)) {
                n = std::max(n, e.n);
            }
        }
        Iteration it;
        it.id = id;
        it.n = n + 1;
        it.request = task->prompt();
        it.at = now ? app::journalTime(*now - std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                                     std::chrono::duration<double>(task->elapsedSeconds())))
                    : std::string(at);
        it.task = task;
        it.assistant = task->assistant();
        it.account = account_;
        if (weeklyProbe_) {
            it.weeklyBefore = weeklyProbe_();
        }
        app::JournalIteration rec;
        rec.id = it.id;
        rec.n = it.n;
        rec.request = it.request;
        rec.assistant = ai::assistantWords(it.assistant).id;
        rec.at = it.at;
        records.push_back(app::iterationRecord(rec));
        // The person's words, verbatim: what they typed (one record per message), or the prompt itself.
        std::vector<std::string> texts;
        if (const auto e = expected_.find(task->id()); e != expected_.end()) {
            texts = std::move(e->second);
            expected_.erase(e);
        }
        if (texts.empty()) {
            texts.push_back(task->prompt());
        }
        it.said.first = it.said.persons = texts.size();
        for (std::size_t k = 0; k < texts.size(); ++k) {
            app::JournalMessage m;
            m.id = personMessageId(it.id, k + 1);
            m.iteration = it.id;
            m.role = "person";
            m.text = std::move(texts[k]);
            m.at = it.at;
            records.push_back(app::messageRecord(m));
            messages_.push_back(std::move(m));
        }
        iterations_.push_back(std::move(it));
    }
    for (Iteration& it : iterations_) {
        if (!it.task || it.outcome) {
            continue;
        }
        if (!it.task->finished()) {
            syncSaid(it, at, records);
        }
        // `finished()` is an acquire load: a terminal state promises the outcome is already written.
        if (!it.task->finished()) {
            continue;
        }
        syncSaid(it, at, records); // everything but the last reply
        const ai::TaskOutcome o = it.task->outcome();
        const std::vector<ai::TaskReply> replies = it.task->replies();
        const bool closingRecorded = !replies.empty() && it.said.replies == replies.size() && replies.back().text == o.summary;
        if (it.said.replies < replies.size() && replies.back().text != o.summary) {
            app::JournalMessage m;
            m.id = orchestratorReplyId(it.id, ++it.said.replies);
            m.iteration = it.id;
            m.role = "orchestrator";
            m.text = replies.back().text;
            m.at = std::string(at);
            records.push_back(app::messageRecord(m));
            messages_.push_back(std::move(m));
        }
        const IterationStatus status = statusOf(it.task->state(), o);
        app::JournalOutcome j = outcomeFrom(it.id, status, o, std::string(at));
        if (weeklyProbe_) {
            it.weeklyAfter = weeklyProbe_();
        }
        j.weeklyBefore = it.weeklyBefore;
        j.weeklyAfter = it.weeklyAfter;
        // ADR-2420: what the agents did, before the outcome that closes the iteration. The control plane's own list,
        // verbatim; each agent's closing words as a message of its own.
        for (const DelegationView& d : delegationViews(it)) {
            app::JournalDelegation rec = delegationOf(d, it.id, std::string(at));
            records.push_back(app::delegationRecord(rec));
            if (!d.summary.empty()) {
                app::JournalMessage m;
                m.id = agentMessageId(it.id, d.toolUseId);
                m.iteration = it.id;
                m.role = "agent";
                m.agent = d.agent;
                m.delegation = d.id;
                m.text = d.summary;
                m.at = std::string(at);
                records.push_back(app::messageRecord(m));
                messages_.push_back(std::move(m));
            }
            it.delegations.push_back(std::move(rec));
        }
        records.push_back(app::outcomeRecord(j));
        it.outcome = std::move(j);
        // What the session returned: the orchestrator's closing words, verbatim. A failure's reason is the outcome's
        // error (a system card), not a message, unless the orchestrator said something of its own.
        if (!closingRecorded && !o.summary.empty() && (status == IterationStatus::Done || o.summary != o.error)) {
            app::JournalMessage m;
            m.id = orchestratorMessageId(it.id);
            m.iteration = it.id;
            m.role = "orchestrator";
            m.text = o.summary;
            m.at = std::string(at);
            records.push_back(app::messageRecord(m));
            messages_.push_back(std::move(m));
        }
    }
    if (!records.empty()) {
        ++revision_;
    }
    return records;
}

void IterationLog::syncSaid(Iteration& it, std::string_view at, std::vector<nlohmann::json>& records) {
    const std::vector<ai::TaskMessage> messages = it.task->messages();
    const std::vector<ai::TaskReply> replies = it.task->replies();
    const auto record = [&](std::string id, const char* role, const std::string& text) {
        app::JournalMessage m;
        m.id = std::move(id);
        m.iteration = it.id;
        m.role = role;
        m.text = text;
        m.at = std::string(at);
        records.push_back(app::messageRecord(m));
        messages_.push_back(std::move(m));
    };
    Iteration::Said& s = it.said;
    for (;;) {
        if (s.replies < replies.size() && replies[s.replies].after <= s.messages) {
            const bool answered = std::any_of(messages.begin() + static_cast<std::ptrdiff_t>(s.messages), messages.end(),
                                              [](const ai::TaskMessage& m) { return m.state == ai::TaskMessage::State::Read; });
            if (s.replies + 1 == replies.size() && !answered) {
                return; // it may be the closing one
            }
            record(orchestratorReplyId(it.id, s.replies + 1), "orchestrator", replies[s.replies].text);
            ++s.replies;
            continue;
        }
        if (s.messages == messages.size()) {
            return;
        }
        const ai::TaskMessage& m = messages[s.messages];
        if (m.state == ai::TaskMessage::State::Read) {
            record(messageId(it.id, m.id), "person", m.text);
        } else if (m.state != ai::TaskMessage::State::Returned) {
            return; // what follows it is recorded after it
        }
        ++s.messages;
    }
}

std::string IterationLog::messageId(std::string_view iteration, const std::string& deliveredId) {
    Iteration* it = mutableFind(iteration);
    if (it == nullptr) {
        return {};
    }
    const auto [at, fresh] = it->said.ids.try_emplace(deliveredId);
    if (fresh) {
        at->second = personMessageId(it->id, ++it->said.persons);
        ++revision_;
    }
    return at->second;
}

std::vector<std::pair<std::string, std::string>> IterationLog::takeReturned() {
    std::vector<std::pair<std::string, std::string>> out;
    for (Iteration& it : iterations_) {
        if (!it.task) {
            continue;
        }
        for (const ai::TaskMessage& m : it.task->messages()) {
            if (m.state == ai::TaskMessage::State::Returned && it.said.returned.insert(m.id).second) {
                out.emplace_back(messageId(it.id, m.id), m.text);
            }
        }
    }
    return out;
}

Iteration* IterationLog::mutableFind(std::string_view id) {
    const auto it = std::find_if(iterations_.begin(), iterations_.end(), [&](const Iteration& i) { return i.id == id; });
    return it == iterations_.end() ? nullptr : &*it;
}

void IterationLog::expectMessages(std::string taskId, std::vector<std::string> messages) {
    expected_[std::move(taskId)] = std::move(messages);
}

const Iteration* IterationLog::newestWork() const {
    for (auto it = iterations_.rbegin(); it != iterations_.rend(); ++it) {
        if (!isConversation(*it)) {
            return &*it;
        }
    }
    return nullptr;
}

bool isConversation(const Iteration& it) {
    const IterationStatus s = statusOf(it);
    if (s != IterationStatus::Working && s != IterationStatus::Done) {
        return false;
    }
    if (!it.delegations.empty()) {
        return false;
    }
    if (it.task) {
        if (!delegationViews(it).empty()) {
            return false;
        }
        for (const ai::Activity& a : it.task->activities()) {
            if (a.mutates && (a.kind == ai::ActivityKind::ToolStarted || a.kind == ai::ActivityKind::ToolCompleted)) {
                return false; // it started a change
            }
            if (!a.agent.empty() && !isOrchestratorRole(a.agent)) {
                return false; // an agent is working
            }
        }
    }
    if (s == IterationStatus::Working) {
        return true;
    }
    if (!it.outcome) {
        return false;
    }
    const app::JournalOutcome& o = *it.outcome;
    if (o.rolledBack || changedSomething(o)) {
        return false;
    }
    if (o.affected.is_object()) {
        if (const auto j = o.affected.find("jobs"); j != o.affected.end() && !j->empty()) {
            return false; // it rendered
        }
    }
    if (o.byAgent.is_object()) {
        for (const auto& [role, v] : o.byAgent.items()) {
            if (!isOrchestratorRole(role) && v.is_object() && v.value("toolCalls", 0) > 0) {
                return false;
            }
        }
    }
    return true;
}

const Iteration* IterationLog::find(std::string_view id) const {
    for (const Iteration& it : iterations_) {
        if (it.id == id) {
            return &it;
        }
    }
    return nullptr;
}

std::set<std::string> IterationLog::taskIds() const {
    std::set<std::string> out = foreign_;
    for (const Iteration& it : iterations_) {
        if (it.task) {
            out.insert(it.task->id());
        }
    }
    return out;
}

std::vector<const Iteration*> IterationLog::unfinished() const {
    std::vector<const Iteration*> out;
    for (const Iteration& it : iterations_) {
        if (it.task && !it.outcome) {
            out.push_back(&it);
        }
    }
    return out;
}

IterationStatus statusOf(const Iteration& it) {
    if (it.task) {
        if (!it.task->finished() && claude::pauseOf(*it.task)) {
            return IterationStatus::Paused;
        }
        if (!it.task->finished() && it.task->state() == ai::TaskState::Held) {
            if (const auto hold = it.task->hold()) {
                if (hold->reason == ai::TaskHold::Reason::Decision) {
                    return IterationStatus::HeldDecision;
                }
                return hold->showEnded ? IterationStatus::ShowEnded : IterationStatus::HeldShow;
            }
        }
        return statusOf(it.task->state(), {});
    }
    return statusFromJournal(it.outcome);
}

bool rolledBack(const Iteration& it) {
    if (it.task && it.task->finished()) {
        return it.task->outcome().rolledBack;
    }
    return it.outcome && it.outcome->rolledBack;
}

std::string currentStep(const ai::AgentTask& task) {
    // The newest tool the task started (a model turn between tools has no step of its own).
    const std::vector<ai::Activity> all = task.activities();
    for (auto a = all.rbegin(); a != all.rend(); ++a) {
        if (a->kind == ai::ActivityKind::ToolStarted && !a->title.empty()) {
            return a->title;
        }
    }
    return {};
}

std::map<std::string, std::string> agentModelsOf(const ai::ControlPlane* plane) {
    std::map<std::string, std::string> out;
    if (plane != nullptr) {
        return plane->agentModelsNow();
    }
    return out;
}

std::int64_t liveSecond(const IterationLog& log) {
    for (const Iteration& it : log.iterations()) {
        if (it.task != nullptr && !it.task->finished()) {
            return static_cast<std::int64_t>(it.task->elapsedSeconds());
        }
    }
    return -1;
}

std::optional<double> weeklyUtilisation(const ai::ControlPlane* plane) {
    if (plane == nullptr) {
        return std::nullopt;
    }
    const std::optional<claude::Usage> u = claude::usage(plane, {}, claude::activeAccount(*plane));
    if (!u || !u->utilization || !u->rateLimitType.starts_with("seven_day")) {
        return std::nullopt;
    }
    return u->utilization;
}

std::string weeklyGuardText(std::optional<double> weekly) {
    if (!weekly || !(*weekly >= kWeeklyGuardAt - 1e-9)) {
        return {};
    }
    return fmt::format("This account is at {}% of its weekly limit.", static_cast<int>(std::lround(*weekly * 100.0)));
}

std::vector<studio::AgentLine> agentLines(const Iteration& it, const LiveAgents& live, double elapsed) {
    std::vector<studio::AgentLine> out;
    const std::vector<DelegationView> views = delegationViews(it);
    if (views.empty()) {
        return out;
    }
    const std::vector<AgentUsage> usage = agentUsage(live.byAgent, live.orchestratorModel, live.agentModels);
    const auto usageOf = [&](const std::string& role) {
        for (const AgentUsage& u : usage) {
            if (u.role == role) {
                return u;
            }
        }
        AgentUsage none;
        none.role = role;
        return none;
    };
    const std::vector<ai::Activity> steps = it.task ? it.task->activities() : std::vector<ai::Activity>{};
    const bool anyRunning = std::any_of(views.begin(), views.end(), [](const DelegationView& v) { return v.running(); });
    {
        studio::AgentLine l;
        l.role = ai::kOrchestratorRole;
        l.label = agentLabel(l.role);
        l.running = it.task != nullptr && !it.task->finished();
        l.waiting = anyRunning && !(it.task != nullptr && it.task->turnRunning()); // only between its own turns
        for (auto a = steps.rbegin(); a != steps.rend(); ++a) {
            if (a->kind == ai::ActivityKind::ToolStarted && !a->title.empty() && activityAgent(*a).empty()) {
                l.step = a->title;
                break;
            }
        }
        const AgentUsage u = usageOf(l.role);
        l.toolCalls = u.toolCalls;
        l.tokens = u.tokens();
        l.model = u.model;
        l.seconds = elapsed;
        out.push_back(std::move(l));
    }
    std::vector<std::string> roles;
    for (const DelegationView& v : views) {
        if (std::find(roles.begin(), roles.end(), v.agent) == roles.end()) {
            roles.push_back(v.agent);
        }
    }
    std::stable_sort(roles.begin(), roles.end(), [](const std::string& a, const std::string& b) {
        return (a == "art" ? 0 : a == "engine" ? 1 : 2) < (b == "art" ? 0 : b == "engine" ? 1 : 2);
    });
    for (const std::string& role : roles) {
        studio::AgentLine l;
        l.role = role;
        l.label = agentLabel(role);
        double began = elapsed;
        int calls = 0;
        for (const DelegationView& v : views) {
            if (v.agent != role) {
                continue;
            }
            calls += v.toolCalls;
            if (v.running()) {
                l.running = true;
                began = std::min(began, v.startedAt);
            }
        }
        l.finished = !l.running;
        if (l.running) {
            l.seconds = std::max(0.0, elapsed - began);
            for (auto a = steps.rbegin(); a != steps.rend(); ++a) {
                if (a->kind == ai::ActivityKind::ToolStarted && !a->title.empty() && a->agent == role) {
                    l.step = a->title;
                    break;
                }
            }
        }
        const AgentUsage u = usageOf(role);
        l.toolCalls = u.toolCalls > 0 ? u.toolCalls : calls;
        l.tokens = u.tokens();
        l.model = u.model;
        out.push_back(std::move(l));
    }
    return out;
}

std::vector<studio::AgentTask> agentsProjection(const IterationLog& log, const LiveAgents* live) {
    std::vector<studio::AgentTask> out;
    const auto& its = log.iterations();
    for (auto i = its.rbegin(); i != its.rend(); ++i) {
        if (!i->live()) {
            continue;
        }
        const IterationStatus s = statusOf(*i);
        studio::AgentTask t;
        t.id = i->id;
        t.label = fmt::format("#{} {}", i->n, i->request);
        t.state = std::string(agentStateName(s, rolledBack(*i)));
        t.agent = "Assistant";
        t.assistant = ai::assistantWords(i->assistant).name;
        t.needsYou = (s == IterationStatus::NeedsDecision || s == IterationStatus::HeldDecision ||
                      s == IterationStatus::ShowEnded)
                         ? 1
                         : 0;
        t.finished = isTerminal(s);
        t.phase = s == IterationStatus::NeedsDecision ? studio::AgentTask::Phase::Deciding
                  : s == IterationStatus::Paused      ? studio::AgentTask::Phase::Paused
                  : isHeld(s)                         ? studio::AgentTask::Phase::Held
                                                      : studio::AgentTask::Phase::Working;
        t.heldForShow = s == IterationStatus::HeldShow;
        if (!t.finished && i->task != nullptr) {
            t.step = currentStep(*i->task);
            if (live != nullptr && out.empty()) {
                t.lines = agentLines(*i, *live, i->task->elapsedSeconds());
                t.weeklyShare = WeeklyReading{i->weeklyBefore, log.weeklyNow()}.share();
            }
        }
        out.push_back(std::move(t));
    }
    return out;
}

// ---- gates -------------------------------------------------------------------------------------------------------

Gate sendGate(const ComposerFacts& f) {
    if (!f.hasPlane) {
        return {GateState::Hidden, "This build has no assistant", {}};
    }
    switch (f.step) {
    case AssistantStep::Choose: return {GateState::Disabled, "Choose Claude or Gemini first", {}};
    case AssistantStep::SetUp: return {GateState::Disabled, f.about.problem, "Settings > Gemini"};
    case AssistantStep::Notice: return {GateState::Disabled, "Read what goes to Google first", {}};
    case AssistantStep::Project: return {GateState::Disabled, "Agree to send this project to Google first", {}};
    case AssistantStep::None: break;
    }
    if (!f.configured) {
        return {GateState::Disabled, f.assistant == ai::AssistantKind::Gemini ? "Set up Gemini first" : "Sign in to a Claude account first",
                ai::assistantWords(f.assistant).settings};
    }
    if (!f.projectOpen) {
        return {GateState::Disabled, "Open a project first", {}};
    }
    if (!f.blocked.empty()) {
        return {GateState::Disabled, f.blocked, {}};
    }
    const bool running = f.taskRunning && !(f.takesMessages && f.openNotes > 0); // notes alone can go to one that reads now
    if (!f.hasText && (running || (f.waiting == 0 && f.openNotes == 0))) {
        return {GateState::Disabled, "Describe a change first", {}};
    }
    return Gate::ok();
}

SendAction sendAction(const ComposerFacts& f) {
    return !f.taskRunning ? SendAction::Start : f.takesMessages ? SendAction::Deliver : SendAction::Queue;
}

bool flushWaiting(const ComposerFacts& f, std::optional<IterationStatus> last) {
    if (f.waiting == 0 || !f.hasPlane || !f.configured || !f.projectOpen || f.taskRunning || f.showActive || !f.blocked.empty() || !last) {
        return false;
    }
    return *last == IterationStatus::Done || *last == IterationStatus::Failed;
}

AgentAccess agentAccessFor(const ProjectAccessFacts& f) {
    AgentAccess out;
    if (f.gone && !f.followsWhen.empty()) {
        // AV Gen goes on there by itself: a copy is not the thing to do.
        out.blocked = "The agents can't work here until " + f.followsWhen + ": this project was moved.";
        return out;
    }
    out.blocked = f.gone       ? "The agents can't work here: this project was moved or deleted."
                  : f.closed   ? "The agents can't work here: AV Gen keeps them out of this folder."
                  : f.readOnly ? "The agents can't work here: this folder can't be changed."
                               : "";
    out.offerSaveCopy = !out.blocked.empty();
    return out;
}

std::string outsideFilesLine(std::size_t files) {
    if (files == 0) {
        return {};
    }
    return files == 1 ? std::string("1 file is outside this project, so the agents may not be able to open it.")
                      : std::to_string(files) + " files are outside this project, so the agents may not be able to open them.";
}

AgentAccess withOutsideFiles(AgentAccess access, const std::vector<OutsideFile>& listed, std::size_t total,
                             const std::vector<std::filesystem::path>& readable) {
    if (!access.blocked.empty()) {
        return access; // nothing is sent, and nothing could be brought in
    }
    const auto resolved = [](const std::filesystem::path& p) {
        std::error_code ec;
        const std::filesystem::path r = std::filesystem::weakly_canonical(p, ec);
        return ec ? p.lexically_normal() : r;
    };
    std::vector<std::filesystem::path> roots;
    for (const std::filesystem::path& r : readable) {
        roots.push_back(resolved(r));
    }
    access.outside = total > listed.size() ? total - listed.size() : 0;
    for (const OutsideFile& f : listed) {
        const std::filesystem::path file = resolved(f.path);
        if (std::ranges::any_of(roots, [&](const auto& root) { return ai::pathWithin(file, root); })) {
            continue;
        }
        ++access.outside;
        access.importable = access.importable || f.importable;
    }
    return access;
}

Gate stopGate(const ComposerFacts& f) {
    if (!f.hasPlane) {
        return {GateState::Hidden, "This build has no assistant", {}};
    }
    if (!f.taskRunning) {
        return {GateState::Disabled, "No iteration is running", {}};
    }
    return Gate::ok();
}

Gate undoIterationGate(const Iteration* it, std::uint64_t historyState, bool historyCanUndo) {
    if (it == nullptr) {
        return {GateState::Disabled, "No iteration to undo", {}};
    }
    if (!it->task) {
        return {GateState::Disabled, "Undo belongs to the Studio run that made this iteration",
                "use Edit > Undo for this run's edits"};
    }
    if (!it->task->finished()) {
        return {GateState::Busy, "The iteration is still running", "Stop rolls it back"};
    }
    switch (ui::taskUndoState(it->task->outcome().editState, historyState, historyCanUndo)) {
    case ui::TaskUndo::Available: return Gate::ok();
    case ui::TaskUndo::Superseded:
        return {GateState::Disabled, "Later edits came after this iteration", "undo them first with Edit > Undo"};
    case ui::TaskUndo::None: break;
    }
    return {GateState::Disabled, "This iteration changed nothing that can be undone", {}};
}

std::uint64_t iterationHistoryState(const EditHistory& history, std::uint64_t taskEditState, int* entries) {
    if (entries != nullptr) {
        *entries = 1;
    }
    const std::size_t n = history.undoSize();
    if (history.stateId() != taskEditState && n >= 2) {
        const auto all = history.undoEntries();
        if (all.back().command != nullptr && all.back().command->label == seq::kOrganisedLabel) {
            if (all[n - 2].state == taskEditState) {
                if (entries != nullptr) {
                    *entries = 2;
                }
                return taskEditState;
            }
        }
    }
    return history.stateId();
}

void nameIterationEdits(const IterationLog& log, EditHistory& history, std::set<std::string>& done) {
    for (const Iteration& it : log.iterations()) {
        if (!it.task || !it.task->finished() || done.count(it.id) != 0) {
            continue;
        }
        const std::uint64_t state = it.task->outcome().editState;
        if (state == 0) {
            done.insert(it.id);
            continue;
        }
        if (history.relabel(state, fmt::format("Iteration {}: {}", it.n, it.request))) {
            done.insert(it.id);
        } else if (!history.isUndone(state)) {
            done.insert(it.id); // trimmed away: nothing left to name
        }
    }
}

std::string composerSendText(std::string_view draft) {
    std::size_t end = draft.size();
    while (end > 0 && std::isspace(static_cast<unsigned char>(draft[end - 1])) != 0) {
        --end;
    }
    return std::string(draft.substr(0, end));
}

std::string attachmentFileName(std::string_view name) {
    std::string out;
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        out += (c == '/' || c == '\\' || c == ':' || u < 0x20 || u == 0x7f) ? '_' : c;
    }
    // Leading dots would hide the file or name "..".
    out.erase(0, out.find_first_not_of(". "));
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) {
        out.pop_back();
    }
    return out.empty() ? std::string("attachment") : out;
}

std::filesystem::path uniqueAttachmentPath(const std::filesystem::path& dir, const std::string& name) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path candidate = dir / name;
    const fs::path base(name);
    for (int n = 2; fs::exists(fs::symlink_status(candidate, ec)) && n < 10000; ++n) {
        candidate = dir / (base.stem().string() + "-" + std::to_string(n) + base.extension().string());
    }
    return candidate;
}

std::vector<std::filesystem::path> pictureFiles(const std::vector<std::filesystem::path>& files) {
    static constexpr std::array<std::string_view, 9> kPictures{".png",  ".jpg", ".jpeg", ".gif", ".webp",
                                                               ".bmp",  ".tif", ".tiff", ".heic"};
    std::vector<std::filesystem::path> out;
    for (const std::filesystem::path& f : files) {
        std::string ext = f.extension().string();
        std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (std::ranges::find(kPictures, ext) != kPictures.end()) {
            out.push_back(f);
        }
    }
    return out;
}

bool folderClosedToAgents(const std::filesystem::path& folder, const ai::FileAccessEnv& env) {
    std::error_code ec;
    const std::filesystem::path real = std::filesystem::weakly_canonical(folder, ec);
    return ai::ClosedPlaces(ai::deniedReadPaths(env)).holds(ec ? folder : real);
}

PasteKind pasteKind(const platform::PasteboardContents& c) {
    // Copied files first: Finder also puts the file's name there as words, and its icon as a picture.
    if (!c.files.empty()) {
        return pictureFiles(c.files).empty() ? PasteKind::Text : PasteKind::Files;
    }
    if (!c.picture) {
        return PasteKind::Text;
    }
    const auto first = c.text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return PasteKind::Picture;
    }
    const std::string text = c.text.substr(first, c.text.find_last_not_of(" \t\r\n") - first + 1);
    const bool address = text.find_first_of(" \t\r\n") == std::string::npos &&
                         (text.starts_with("http://") || text.starts_with("https://") || text.starts_with("file://") ||
                          text.starts_with("data:") || text.starts_with("blob:"));
    return address || text == c.urlName ? PasteKind::Picture : PasteKind::Text;
}

std::filesystem::path writePastedPicture(const platform::PasteboardPicture& picture, const std::filesystem::path& folder,
                                         std::string& error) {
    namespace fs = std::filesystem;
    const auto header = assets::imageSizeFromMemory(picture.bytes);
    if (!header) {
        error = "The picture on the clipboard could not be read.";
        return {};
    }
    if (picture.bytes.size() > kPastedPictureBytes ||
        std::uint64_t(header->width) * header->height > kPastedPicturePixels) {
        error = "That picture is too large to attach.";
        return {};
    }
    if (auto there = projectFolderThere(folder); !there) {
        error = there.error().message;
        return {};
    }
    const fs::path dir = folder / "references";
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        error = "Could not save the pasted picture in this project.";
        return {};
    }
    for (int n = 1; n < 100000; ++n) {
        const std::string stem = "Pasted picture " + std::to_string(n);
        if (std::ranges::any_of(std::array{".png", ".jpg", ".gif"},
                                [&](const char* ext) { return fs::exists(fs::symlink_status(dir / (stem + ext), ec)); })) {
            continue;
        }
        const fs::path target = dir / (stem + "." + picture.extension);
        std::FILE* out = std::fopen(target.c_str(), "wbx"); // never over anything, never through a link
        if (out == nullptr) {
            break;
        }
        const bool whole = std::fwrite(picture.bytes.data(), 1, picture.bytes.size(), out) == picture.bytes.size();
        if (std::fclose(out) != 0 || !whole) {
            fs::remove(target, ec);
            break;
        }
        return target;
    }
    error = "Could not save the pasted picture in this project.";
    return {};
}

std::filesystem::path copyReference(const std::filesystem::path& source, const std::filesystem::path& folder,
                                    std::string& error) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_regular_file(source, ec)) {
        error = source.filename().string() + " is not a file";
        return {};
    }
    if (auto there = projectFolderThere(folder); !there) {
        error = there.error().message;
        return {};
    }
    const fs::path dir = folder / "references";
    fs::create_directories(dir, ec);
    if (ec) {
        error = "Could not make the references folder: " + ec.message();
        return {};
    }
    const fs::path target = uniqueAttachmentPath(dir, attachmentFileName(source.filename().string()));
    // copy_file never follows a link at the target; the source's bytes are copied, not linked.
    fs::copy_file(source, target, fs::copy_options::none, ec);
    if (ec) {
        error = "Could not copy " + source.filename().string() + ": " + ec.message();
        return {};
    }
    return target;
}

Result<UnpackedReference> unpackReference(const std::filesystem::path& source, const std::filesystem::path& folder,
                                          const assets::ArchiveLimits& limits, const std::atomic<bool>* cancel) {
    namespace fs = std::filesystem;
    std::string error;
    const fs::path copy = copyReference(source, folder, error);
    if (copy.empty()) {
        return fail(error);
    }
    const fs::path refs = folder / "references";
    const std::string stem = attachmentFileName(assets::archiveStem(fs::path(attachmentFileName(source.filename().string()))));
    std::error_code ec;
    fs::path target = refs / stem;
    for (int n = 2; fs::exists(fs::symlink_status(target, ec)) && n < 10000; ++n) {
        target = refs / fmt::format("{}-{}", stem, n);
    }
    auto unpacked = assets::unpackArchive(copy, target, limits, cancel);
    if (!unpacked) {
        fs::remove(copy, ec); // the archive is not kept when it could not be unpacked
        return std::unexpected(unpacked.error());
    }
    UnpackedReference out;
    out.archiveCopy = copy;
    out.folder = target;
    out.skipped = unpacked->skipped.size();
    const std::string base = "references/" + target.filename().string() + "/";
    for (const fs::path& f : unpacked->files) {
        out.files.push_back(base + f.generic_string());
    }
    log::info("create: unpacked {} into {} ({} files, {} skipped)", source.filename().string(), target.string(),
              out.files.size(), out.skipped);
    return out;
}

bool isVideoAttachment(const std::filesystem::path& file) {
    std::string ext = file.extension().string();
    std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    static constexpr std::array<std::string_view, 6> kVideo{".mov", ".mp4", ".m4v", ".mkv", ".webm", ".avi"};
    return std::ranges::find(kVideo, ext) != kVideo.end();
}

Result<UnpackedReference> videoReference(const std::filesystem::path& source, const std::filesystem::path& folder) {
    std::string error;
    UnpackedReference out;
    out.archiveCopy = copyReference(source, folder, error);
    if (out.archiveCopy.empty()) {
        return fail(error);
    }
    const auto info = footage::inspect(out.archiveCopy);
    out.told = "references/" + out.archiveCopy.filename().string() +
               (info ? " (a video, " + api::footageText(*info) + ")" : " (a video this Mac cannot read: " + info.error().message + ")");
    return out;
}

std::string archiveAttachmentText(const UnpackedReference& u, const std::filesystem::path& folder) {
    namespace fs = std::filesystem;
    constexpr std::size_t kListed = 40;
    std::error_code ec;
    const auto rel = [&](const fs::path& p) {
        const fs::path r = fs::relative(p, folder, ec);
        return (ec || r.empty() ? p : r).generic_string();
    };
    std::string text = rel(u.archiveCopy) + ", unpacked into " + rel(u.folder) + "/";
    if (u.files.empty()) {
        return text + " (no files in it)";
    }
    text += ": ";
    for (std::size_t i = 0; i < u.files.size() && i < kListed; ++i) {
        text += (i > 0 ? ", " : "") + u.files[i];
    }
    if (u.files.size() > kListed) {
        text += fmt::format(", and {} more in {}/", u.files.size() - kListed, rel(u.folder));
    }
    return text;
}

std::string withAttachments(std::string_view text, const std::vector<std::string>& relativePaths) {
    if (relativePaths.empty()) {
        return std::string(text);
    }
    std::string line = "Attached: ";
    for (std::size_t i = 0; i < relativePaths.size(); ++i) {
        line += (i > 0 ? ", " : "") + relativePaths[i];
    }
    return text.empty() ? line : std::string(text) + "\n\n" + line;
}

// ---- Steps -------------------------------------------------------------------------------------------------------

std::vector<ai::Activity> visibleSteps(const std::vector<ai::Activity>& activities) {
    std::vector<ai::Activity> out;
    for (const ai::Activity& a : activities) {
        if (a.kind == ai::ActivityKind::StateChanged || a.kind == ai::ActivityKind::TaskStarted ||
            a.kind == ai::ActivityKind::PersonMessage) { // a message is in the thread, not a step
            continue;
        }
        out.push_back(a);
    }
    return out;
}

namespace {
// A step's agent: the connection that made the call. The delegation's own start and end are the orchestrator's hand-off.
std::string stepRole(const ai::Activity& a) {
    if (a.kind == ai::ActivityKind::DelegationStarted || a.kind == ai::ActivityKind::DelegationFinished) {
        return {};
    }
    return activityAgent(a);
}
} // namespace

std::vector<StepFilterChip> stepFilterChips(const std::vector<ai::Activity>& steps) {
    std::map<std::string, std::size_t> counts; // "" is the orchestrator
    std::vector<std::string> order{""};
    for (const ai::Activity& a : steps) {
        const std::string role = stepRole(a);
        if (!counts.contains(role) && role != "") {
            order.push_back(role);
        }
        ++counts[role];
    }
    std::vector<StepFilterChip> out;
    if (order.size() < 2) {
        return out; // nobody but the orchestrator: no filter
    }
    out.push_back({"", "All", steps.size()});
    for (const std::string& role : order) {
        out.push_back({role.empty() ? std::string("avgen") : role, agentLabel(role), counts[role]});
    }
    return out;
}

std::vector<ai::Activity> filterSteps(const std::vector<ai::Activity>& steps, std::string_view role) {
    if (role.empty()) {
        return steps;
    }
    std::vector<ai::Activity> out;
    for (const ai::Activity& a : steps) {
        if (isOrchestratorRole(role) ? stepRole(a).empty() : stepRole(a) == role) {
            out.push_back(a);
        }
    }
    return out;
}

std::string journalNote(const JournalFacts& f) {
    if (!f.projectOpen) {
        return {};
    }
    if (!f.hasFolder) {
        return "Not recorded: this project has no folder yet";
    }
    if (!f.writable) {
        return "Not recorded: this project is read-only";
    }
    if (!f.lastError.empty()) {
        return "Not recorded: " + f.lastError;
    }
    if (f.read.skipped() > 0) {
        return fmt::format("{} journal line(s) not read (written by a newer Studio, or cut short)", f.read.skipped());
    }
    return {};
}

// ---- the model ---------------------------------------------------------------------------------------------------

CreateModel::CreateModel(std::string runToken) : runToken_(std::move(runToken)) { log_.reset({}, runToken_); }

void CreateModel::adoptProject(std::set<std::string> foreign) {
    journalError_.clear();
    journalFile_.clear();
    journalWritable_ = false;
    app::JournalState journal;
    if (store != nullptr && store->session.projectOpen() && !store->session.project.folder.empty()) {
        journalFile_ = app::journalPath(store->session.project.folder);
        journalWritable_ = store->session.project.writable;
        if (auto read = app::readJournal(journalFile_)) {
            journal = std::move(*read);
        } else {
            journalError_ = read.error().message;
        }
    }
    // U-20: the project's assistant continues the conversation its journal names (a reopened project resumes it), in
    // the project's folder; a project with no folder works in the plane's scratch folder.
    lastSession_ = journal.session ? journal.session->claudeSession + "\n" + journal.session->account : std::string{};
    if (plane != nullptr) {
        const bool folder = store != nullptr && store->session.projectOpen() && !store->session.project.folder.empty();
        plane->allowProjectForGemini(std::nullopt); // `update` says when it may
        plane->setProject(folder ? std::filesystem::path(store->session.project.folder) : std::filesystem::path{},
                          journal.session ? journal.session->claudeSession : std::string{}, journal.geminiSession);
        sessionGeneration_ = plane->conversation().generation;
        geminiGeneration_ = plane->geminiConversation().generation;
        lastGemini_ = journal.geminiSession;
        setBriefings();
    }
    review_.load(journal.reviewSet, journal.reviews);
    notes_.reset(std::move(journal.notes));
    log_.reset(std::move(journal), runToken_, std::move(foreign));
    waiting_.clear();
}

void CreateModel::setBriefings() {
    // ADR-3400: what the other assistant did meanwhile. Without a journal the plane tells it from this run's requests.
    plane->setHandover(journalFile_.empty() || !journalWritable_
                           ? std::function<std::string(ai::AssistantKind)>{}
                           : [file = journalFile_](ai::AssistantKind kind) {
                                 auto read = app::readJournal(file);
                                 return read ? app::journalHandover(*read, ai::assistantWords(kind).id) : std::string{};
                             });
    // OQ6: a conversation whose transcript is lost is briefed afresh from this project's journal, read when needed.
    plane->setPrimer([file = journalFile_] {
        if (file.empty()) {
            return std::string{};
        }
        auto read = app::readJournal(file);
        return read ? app::journalPrimer(*read) : std::string{};
    });
}

void CreateModel::projectMoved(const FolderMove& move) {
    if (!move.apply(journalFile_)) {
        return;
    }
    for (Pending& p : pending_) {
        move.apply(p.journal);
    }
    record(notes_.projectMoved(move));
    if (plane != nullptr) {
        plane->projectMoved(move.to);
        setBriefings();
    }
}

void CreateModel::append(const nlohmann::json& record) { write({record}, journalFile_, journalWritable_); }

void CreateModel::write(const std::vector<nlohmann::json>& records, const std::filesystem::path& file, bool writable) {
    if (!records.empty()) {
        ++journalWrites_;
    }
    if (records.empty() || file.empty() || !writable) {
        return; // no folder, or read-only: the rail is kept in memory only (journalNote says so)
    }
    for (const nlohmann::json& r : records) {
        if (auto w = app::appendJournalRecord(file, r); !w) {
            journalError_ = w.error().message;
            log::warn("create: {}", journalError_);
            return;
        }
    }
}

void CreateModel::record(const std::optional<nlohmann::json>& r) {
    if (r) {
        write({*r}, journalFile_, journalWritable_);
    }
}

void CreateModel::record(const std::vector<nlohmann::json>& rs) { write(rs, journalFile_, journalWritable_); }

std::string CreateModel::addNote(const NoteDraft& draft, std::chrono::system_clock::time_point now) {
    const Iteration* newest = log_.newestWork();
    auto r = notes_.add(draft, runToken_, newest != nullptr ? newest->id : std::string{}, app::journalTime(now));
    if (!r) {
        return {};
    }
    record(r);
    return (*r)["id"].get<std::string>();
}

BriefingFacts CreateModel::briefingFacts() const {
    BriefingFacts f = host.facts ? host.facts() : BriefingFacts{};
    for (const Iteration& it : log_.iterations()) {
        f.iterationNumbers[it.id] = it.n;
    }
    if (const Iteration* newest = log_.newestWork()) {
        f.parentNumber = newest->n;
        if (newest->outcome) {
            f.parentSummary = newest->outcome->summary;
            if (f.parentSummary.empty()) {
                f.parentSummary = newest->outcome->error;
            }
        }
    }
    return f;
}

CreateModel::NotesToSend CreateModel::notesToSend() const {
    NotesToSend out;
    if (notes_.openCount() == 0) {
        return out;
    }
    const BriefingFacts facts = briefingFacts();
    const std::vector<const Note*> open = notes_.open();
    for (const Note* n : open) {
        out.ids.push_back(n->id);
    }
    out.briefing = revisionBriefing(open, facts);
    return out;
}

void CreateModel::notesWent(const NotesToSend& notes, const std::string& iteration, const std::string& message) {
    if (notes.ids.empty()) {
        return;
    }
    record(notes_.markSent(notes.ids, iteration, message));
    if (host.notesSent) {
        host.notesSent();
    }
}

const Iteration* CreateModel::runningHere() const {
    const std::shared_ptr<ai::AgentTask> task = plane != nullptr ? plane->currentTask() : nullptr;
    return task != nullptr && !task->finished() ? log_.find(runToken_ + "/" + task->id()) : nullptr;
}

bool CreateModel::deliverOne(std::string words) {
    const Iteration* it = runningHere();
    if (it == nullptr) {
        return false;
    }
    NotesToSend notes = notesToSend();
    const std::string id = plane->deliver(std::move(words), std::move(notes.briefing));
    if (id.empty()) {
        return false;
    }
    const std::string iteration = it->id;
    notesWent(notes, iteration, log_.messageId(iteration, id));
    return true;
}

bool CreateModel::deliverWaiting() {
    while (!waiting_.empty()) {
        if (!deliverOne(waiting_.front())) {
            return false;
        }
        waiting_.erase(waiting_.begin());
    }
    return true;
}

bool CreateModel::deliver(std::string words) {
    const bool held = !waiting_.empty();
    if (runningHere() == nullptr || !deliverWaiting()) {
        return false;
    }
    if (words.empty()) {
        if (notes_.openCount() == 0) {
            return held;
        }
        words = kRevisionDefaultRequest;
    }
    return deliverOne(std::move(words));
}

std::vector<CreateModel::Addressed> CreateModel::addressed() const {
    std::vector<Addressed> out;
    for (const Note& n : notes_.all()) {
        if (n.status != "sent") {
            continue;
        }
        const Iteration* it = log_.find(n.sentIn);
        if (it == nullptr || statusOf(*it) != IterationStatus::Done) {
            continue;
        }
        auto a = std::find_if(out.begin(), out.end(), [&](const Addressed& e) { return e.iteration == n.sentIn; });
        if (a == out.end()) {
            out.push_back({n.sentIn, it->n, {}});
            a = out.end() - 1;
        }
        a->notes.push_back(n.id);
    }
    return out;
}

void CreateModel::settleNotes() {
    std::set<std::string> sent;
    for (const Note& n : notes_.all()) {
        if (n.status == "sent") {
            sent.insert(n.sentIn);
        }
    }
    for (const std::string& id : sent) {
        const Iteration* it = log_.find(id);
        // Not in this project's log, or ended without finishing (stopped, failed, declined, cut off by a restart): the
        // notes are the person's again.
        if (it == nullptr || (isTerminal(statusOf(*it)) && statusOf(*it) != IterationStatus::Done)) {
            record(notes_.reopenSentWith(id));
        }
    }
}

void CreateModel::update(std::chrono::system_clock::time_point now) {
    if (store == nullptr) {
        return;
    }
    const std::string at = app::journalTime(now);
    if (store->session.known && store->session.generation != generation_) {
        generation_ = store->session.generation;
        if (!sawProject_) {
            sawProject_ = true;
            adoptProject({});
        } else {
            if (host.leaving) {
                host.leaving();
            }
            if (plane != nullptr) {
                write(log_.sync(plane->history(), at), journalFile_, journalWritable_); // the old project's last news
                drainDecisions(at);
            }
            for (const Iteration* it : log_.unfinished()) {
                pending_.push_back({it->task, it->id, journalFile_, journalWritable_});
            }
            std::set<std::string> foreign = log_.taskIds();
            if (plane != nullptr) {
                for (const auto& t : plane->history()) {
                    if (t) {
                        foreign.insert(t->id()); // never adopt the previous project's tasks into this one
                    }
                }
                // Finished tasks go; a running one stays with the plane (clearHistory keeps it) and is written to its
                // own project's journal from `pending_`.
                plane->clearHistory();
            }
            adoptProject(std::move(foreign));
            ++resets_;
        }
    }
    if (plane != nullptr && sawProject_) {
        log_.setAccount(claude::activeAccount(*plane));
        log_.setWeeklyProbe([plane = plane] { return weeklyUtilisation(plane); });
        write(log_.sync(plane->history(), at, now), journalFile_, journalWritable_);
        installDecisionSink();
        drainDecisions(at);
        // U-20: a `session` record whenever this project's Claude conversation (or the account it ran on) changes.
        if (const ai::ClaudeConversation c = plane->conversation();
            c.generation != sessionGeneration_ && !c.claudeSession.empty()) {
            sessionGeneration_ = c.generation;
            if (const std::string key = c.claudeSession + "\n" + c.account; key != lastSession_) {
                lastSession_ = key;
                write({app::sessionRecord(app::JournalSession{c.claudeSession, c.account, at})}, journalFile_,
                      journalWritable_);
            }
        }
        if (const ai::ClaudeConversation c = plane->geminiConversation(); c.generation != geminiGeneration_ && !c.claudeSession.empty()) {
            geminiGeneration_ = c.generation;
            if (c.claudeSession != lastGemini_) {
                lastGemini_ = c.claudeSession;
                write({app::geminiSessionRecord(c.claudeSession, at)}, journalFile_, journalWritable_);
            }
        }
        plane->allowProjectForGemini(!store->session.projectOpen() || projectNeedsConsent()
                                         ? std::nullopt
                                         : std::optional(std::filesystem::path(store->session.project.folder)));
        // Messages it had not read when it ended or paused are held again, before any typed since; their notes are open again.
        std::vector<std::string> back;
        // (A message is returned by a change to its task, so nothing is looked for between changes.)
        if (const std::uint64_t changes = ai::AgentTask::changes(); changes != returnedSeen_) {
            returnedSeen_ = changes;
            for (auto& [id, text] : log_.takeReturned()) {
                record(notes_.reopenSentWithMessage(id));
                back.push_back(std::move(text));
            }
        }
        waiting_.insert(waiting_.begin(), std::make_move_iterator(back.begin()), std::make_move_iterator(back.end()));
        // What is held goes as soon as it can: into the running request, or as the next one.
        const Iteration* newest = log_.newest();
        const ComposerFacts facts = composerFacts(false);
        // A note whose words are being typed belongs to it too: it waits for them.
        const bool typing = !waiting_.empty() && host.typingNote && host.typingNote();
        if (facts.takesMessages && !facts.showActive && !typing) {
            (void)deliverWaiting();
        }
        if (!typing && flushWaiting(facts, newest ? std::optional(statusOf(*newest)) : std::nullopt)) {
            (void)sendWithWaiting({}, now);
        }
    }
    for (auto p = pending_.begin(); p != pending_.end();) {
        if (p->task && p->task->finished()) {
            const ai::TaskOutcome o = p->task->outcome();
            write({app::outcomeRecord(outcomeFrom(p->iterationId, statusOf(p->task->state(), o), o, at))}, p->journal,
                  p->writable);
            p = pending_.erase(p);
        } else {
            ++p;
        }
    }
    const std::array<std::uint64_t, 3> now3{log_.revision(), notes_.revision(), ai::AgentTask::changes()};
    if (now3 != settledFor_) {
        settledFor_ = now3; // taken before, so what settling writes is seen next frame
        settleNotes();
    }
    // The agents as the shell shows them: made again when a task or the log changed, and once a second while one runs.
    const std::array<std::uint64_t, 3> projectionNow{log_.revision(), ai::AgentTask::changes(), resets_};
    const std::int64_t second = liveSecond(log_);
    if (projectionNow == projectedFor_ && second == projectedSecond_ && projections_ > 0) {
        return;
    }
    projectedFor_ = projectionNow;
    projectedSecond_ = second;
    ++projections_;
    LiveAgents live;
    if (plane != nullptr) {
        if (const Iteration* n = log_.newest(); n != nullptr && n->task && !n->task->finished()) {
            live.byAgent = plane->liveByAgent(n->task->elapsedSeconds());
            live.orchestratorModel = plane->assistant() == ai::AssistantKind::Gemini ? plane->gemini().model : plane->claude().model;
            live.agentModels = agentModelsOf(plane);
        }
    }
    store->setAgentTasks(agentsProjection(log_, &live));
}

void CreateModel::installDecisionSink() {
    if (plane == nullptr || sinkPlane_ == plane) {
        return;
    }
    sinkPlane_ = plane;
    plane->setDecisionSink([queue = decisions_](const ai::DecisionRecord& r) {
        const std::lock_guard lock(queue->mutex);
        queue->closed.push_back(r);
    });
}

void CreateModel::drainDecisions(std::string_view at) {
    std::vector<ai::DecisionRecord> closed;
    {
        const std::lock_guard lock(decisions_->mutex);
        closed.swap(decisions_->closed);
    }
    for (const ai::DecisionRecord& r : closed) {
        const std::string iteration = runToken_ + "/" + r.task;
        if (log_.find(iteration) != nullptr) {
            const app::JournalDecision d = journalDecisionFrom(r, iteration, runToken_, std::string(at));
            (void)log_.addDecision(d);
            write({app::decisionRecord(d)}, journalFile_, journalWritable_);
            continue;
        }
        // An iteration of a project no longer open: its decision goes to its own journal.
        for (const Pending& p : pending_) {
            if (p.iterationId == iteration) {
                write({app::decisionRecord(journalDecisionFrom(r, iteration, runToken_, std::string(at)))}, p.journal,
                      p.writable);
                break;
            }
        }
    }
}

bool CreateModel::submit(std::vector<std::string> messages, std::chrono::system_clock::time_point now) {
    return submitWith(std::move(messages), {}, now);
}

bool CreateModel::submitWith(std::vector<std::string> messages, std::string briefing,
                             std::chrono::system_clock::time_point now) {
    if (plane == nullptr) {
        return false;
    }
    std::erase_if(messages, [](const std::string& m) { return m.empty(); });
    const std::string prompt = joinMessages(messages);
    if (prompt.empty()) {
        return false;
    }
    const std::shared_ptr<ai::AgentTask> task = plane->submit(prompt, std::move(briefing));
    if (task == nullptr) {
        return false;
    }
    log_.expectMessages(task->id(), std::move(messages));
    update(now); // the iteration and message records are written now, before the task's first step
    return true;
}

bool CreateModel::sendWithWaiting(std::string draft, std::chrono::system_clock::time_point now) {
    NotesToSend notes = notesToSend();
    // `submitWith` updates the model: nothing may be held then, or it would go a second time.
    std::vector<std::string> held = std::exchange(waiting_, {});
    std::vector<std::string> messages = held;
    if (!draft.empty()) {
        messages.push_back(std::move(draft));
    }
    if (messages.empty() && !notes.ids.empty()) {
        messages.push_back(kRevisionDefaultRequest);
    }
    if (!submitWith(std::move(messages), std::move(notes.briefing), now)) {
        waiting_ = std::move(held);
        return false;
    }
    if (const Iteration* it = log_.newest()) { // the new one: the submit adopted it
        notesWent(notes, it->id);
    }
    return true;
}

const Iteration* CreateModel::lastForClaude() const {
    const auto& its = log_.iterations();
    for (auto it = its.rbegin(); it != its.rend(); ++it) {
        if (it->assistant == ai::AssistantKind::Claude) {
            return &*it;
        }
        // One that was refused before it was sent told Gemini nothing.
        const bool worked = it->outcome ? it->outcome->state == "completed" || it->outcome->modelTurns > 0
                                        : it->task != nullptr && it->task->outcome().iterations > 0;
        if (worked) {
            return nullptr;
        }
    }
    return nullptr;
}

bool CreateModel::projectNeedsConsent() const {
    const Iteration* last = lastForClaude();
    return last != nullptr && last->id != consentedAfter_;
}

void CreateModel::consentProject() {
    if (const Iteration* last = lastForClaude()) {
        consentedAfter_ = last->id;
    }
}

JournalFacts CreateModel::journalFacts() const {
    JournalFacts f;
    f.projectOpen = store != nullptr && store->session.projectOpen();
    f.hasFolder = !journalFile_.empty();
    f.writable = journalWritable_;
    f.lastError = journalError_;
    f.read = log_.readReport();
    return f;
}

ComposerFacts CreateModel::composerFacts(bool hasText) const {
    ComposerFacts f;
    f.hasPlane = plane != nullptr;
    f.projectOpen = store != nullptr && store->session.projectOpen();
    f.assistant = plane != nullptr ? plane->assistant() : ai::AssistantKind::Claude;
    f.about = host.assistant ? host.assistant() : AssistantFacts{};
    const std::shared_ptr<ai::AgentTask> current = plane != nullptr ? plane->currentTask() : nullptr;
    f.taskRunning = current != nullptr && !current->finished();
    if (!f.hasPlane || f.taskRunning) {
        // Nothing is asked in the middle of a request: its Stop and its messages stay where they are.
    } else if (f.about.ask) {
        f.step = AssistantStep::Choose;
    } else if (f.assistant == ai::AssistantKind::Gemini) {
        f.step = !f.about.problem.empty()           ? AssistantStep::SetUp
                 : !plane->gemini().noticeAccepted  ? AssistantStep::Notice
                 : f.projectOpen && projectNeedsConsent() ? AssistantStep::Project
                                                          : AssistantStep::None;
    }
    f.configured = plane != nullptr && f.step == AssistantStep::None && (plane->configured() || (f.assistant == ai::AssistantKind::Gemini && !f.projectOpen));
    f.takesMessages = f.taskRunning && runningHere() != nullptr && plane->takesMessages();
    f.hasText = hasText;
    f.waiting = waiting_.size();
    f.openNotes = notes_.openCount();
    f.showActive = store != nullptr && store->show.active;
    f.blocked = host.blocked ? host.blocked() : std::string{};
    return f;
}

} // namespace avgen::ui::workspace
