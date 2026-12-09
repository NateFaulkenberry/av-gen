#include "ui/workspace/create_decision_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <set>

namespace avgen::ui::workspace {

namespace {

bool showOn(const ai::TaskHold& h) { return !h.showEnded && !h.showReasons.empty(); }

std::string showWords(const std::vector<std::string>& reasons) {
    std::string out;
    for (const std::string& r : reasons) {
        const std::string w = r == "output" ? "an output window" : r == "share" ? "a share" : r == "performance" ? "performance mode" : r;
        out += (out.empty() ? "" : ", ") + w;
    }
    return out;
}

std::string refusedLine(const std::vector<std::string>& refused) {
    if (refused.empty()) {
        return {};
    }
    std::vector<std::string> unique;
    std::set<std::string> seen;
    for (const std::string& r : refused) {
        if (seen.insert(r).second) {
            unique.push_back(r);
        }
    }
    std::string out = fmt::format("{} change{} held back: ", refused.size(), refused.size() == 1 ? "" : "s");
    for (std::size_t i = 0; i < unique.size() && i < 5; ++i) {
        out += (i == 0 ? "" : ", ") + unique[i];
    }
    return out;
}

} // namespace

std::string askingAgentName(std::string_view role) {
    if (role.empty() || role == "avgen" || role == "orchestrator" || role == "assistant") {
        return {};
    }
    std::string out(role);
    out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out + " agent";
}

std::optional<HeldCard> heldCardFor(const std::optional<ai::TaskHold>& hold) {
    if (!hold) {
        return std::nullopt;
    }
    HeldCard c;
    c.showRunning = showOn(*hold);
    c.stopUndoLabel = c.showRunning ? "Undo now (the audience may see a stall)" : "Undo now";
    if (hold->reason == ai::TaskHold::Reason::Decision && hold->decision) {
        const ai::Decision& d = *hold->decision;
        c.kind = HeldKind::Decision;
        c.agent = askingAgentName(d.agent).empty() ? std::string{} : d.agent;
        c.title = c.agent.empty() ? std::string("Waiting for you") : askingAgentName(d.agent) + " asks";
        c.prompt = d.prompt;
        c.detail = d.tool.empty() ? std::string{} : fmt::format("Asked by {}", d.tool);
        c.decisionId = d.id;
        for (const ai::DecisionOption& o : d.options) {
            c.options.push_back({o.id, o.label, o.destructive, o.destructive && d.kind == ai::DecisionKind::SaveDiscardCancel,
                             o.id == d.defaultOption && !o.destructive});
        }
        if (c.showRunning) {
            c.note = "A show is running: an answer is recorded but not applied until the show ends.";
        }
        return c;
    }
    if (hold->showEnded) {
        c.kind = HeldKind::ShowEnded;
        c.title = "Show ended: Resume?";
        c.prompt = "The show has ended. The assistant has not changed anything since it was held. Resume lets it go on.";
        c.detail = refusedLine(hold->refused);
        c.canResume = true;
        return c;
    }
    c.kind = HeldKind::Show;
    c.title = "Held while the show runs";
    c.prompt = hold->showReasons.empty()
                   ? std::string("A show is running. The assistant makes no changes until it ends.")
                   : fmt::format("{} is on, so the assistant makes no changes. It can still look. When the show ends it "
                                 "stays held until you resume it.",
                                 showWords(hold->showReasons));
    c.detail = refusedLine(hold->refused);
    return c;
}

std::optional<HeldCard> heldCardFor(const ai::AgentTask& task) {
    if (task.state() != ai::TaskState::Held || task.finished()) {
        return std::nullopt;
    }
    return heldCardFor(task.hold());
}

std::string heldChip(const std::optional<ai::TaskHold>& hold) {
    const std::optional<HeldCard> c = heldCardFor(hold);
    if (c && c->hasDecision()) {
        return "Waiting for you"; // the chip is the project's state; the card names who asks
    }
    return c ? c->title : std::string("Held");
}

app::JournalDecision journalDecisionFrom(const ai::DecisionRecord& r, const std::string& iteration,
                                         const std::string& runToken, std::string at) {
    app::JournalDecision d;
    d.id = runToken + "/" + r.decision.id;
    d.iteration = iteration;
    d.kind = ai::decisionKindName(r.decision.kind);
    d.prompt = r.decision.prompt;
    d.tool = r.decision.tool;
    d.agent = r.decision.agent;
    for (const ai::DecisionOption& o : r.decision.options) {
        d.options.push_back({o.id, o.label, o.destructive});
    }
    d.defaultOption = r.decision.defaultOption;
    d.answer = r.answer;
    d.answeredBy = r.answeredBy;
    d.applied = r.applied;
    d.note = r.note;
    d.at = std::move(at);
    return d;
}

std::string closedDecisionText(const app::JournalDecision& d) {
    std::string label;
    for (const app::JournalDecisionOption& o : d.options) {
        if (o.id == d.answer) {
            label = o.label;
        }
    }
    std::string out = d.prompt.empty() ? std::string("A question.") : d.prompt;
    if (const std::string who = askingAgentName(d.agent); !who.empty()) {
        out = who + " asked: " + out;
    }
    if (d.answeredBy == "stop" || d.answer == "stopped" || d.answer == "cancelled") {
        return out + " Stopped before you answered.";
    }
    if (d.answeredBy == "engine") {
        return out + " Answered by the engine" + (d.note.empty() ? "." : ": " + d.note);
    }
    out += label.empty() ? fmt::format(" You answered {}.", d.answer) : fmt::format(" You chose {}.", label);
    if (!d.applied && d.answer != d.defaultOption && !d.note.empty()) {
        out.pop_back();
        std::string why = d.note;
        if (why.starts_with("not applied: ")) {
            why.erase(0, 13); // the engine's note already says it; the row says it once
        }
        out += fmt::format(", but it was not applied: {}", why);
        if (out.back() != '.') {
            out += '.';
        }
    }
    return out;
}

} // namespace avgen::ui::workspace
