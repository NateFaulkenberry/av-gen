#include "ui/workspace/create_thread_logic.hpp"

#include "ai/control_plane.hpp"
#include "ai/web_tools.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <map>
#include <set>

namespace avgen::ui::workspace {

// ---- time --------------------------------------------------------------------------------------------------------

namespace {

bool digits(std::string_view s, std::size_t at, std::size_t n, int& out) {
    if (at + n > s.size()) {
        return false;
    }
    int v = 0;
    for (std::size_t i = at; i < at + n; ++i) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        v = (v * 10) + (s[i] - '0');
    }
    out = v;
    return true;
}

std::string firstLine(std::string_view text) {
    const std::size_t nl = text.find('\n');
    return std::string(nl == std::string_view::npos ? text : text.substr(0, nl));
}

} // namespace

std::optional<std::chrono::system_clock::time_point> parseIsoTime(std::string_view s) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    if (!digits(s, 0, 4, y) || s.size() < 19 || s[4] != '-' || !digits(s, 5, 2, mo) || s[7] != '-' ||
        !digits(s, 8, 2, d) || (s[10] != 'T' && s[10] != ' ') || !digits(s, 11, 2, h) || s[13] != ':' ||
        !digits(s, 14, 2, mi) || s[16] != ':' || !digits(s, 17, 2, se)) {
        return std::nullopt;
    }
    std::size_t at = 19;
    if (at < s.size() && s[at] == '.') {
        ++at;
        while (at < s.size() && s[at] >= '0' && s[at] <= '9') {
            ++at;
        }
    }
    long offset = 0;
    if (at < s.size() && (s[at] == '+' || s[at] == '-')) {
        int oh = 0, om = 0;
        if (!digits(s, at + 1, 2, oh)) {
            return std::nullopt;
        }
        const std::size_t m = at + 3 < s.size() && s[at + 3] == ':' ? at + 4 : at + 3;
        (void)digits(s, m, 2, om);
        offset = (s[at] == '-' ? -1 : 1) * ((oh * 3600L) + (om * 60L));
    }
    // Counted, not asked of `timegm`: the C library looks the time zone up on every call, and this runs for every time on
    // screen.
    namespace chr = std::chrono;
    if (mo < 1 || mo > 12) {
        return std::nullopt;
    }
    const chr::sys_days day{chr::year{y} / chr::month{static_cast<unsigned>(mo)} / chr::day{static_cast<unsigned>(d)}};
    const std::int64_t secs = day.time_since_epoch().count() * std::int64_t{86400} + h * 3600L + mi * 60L + se - offset;
    return chr::system_clock::from_time_t(static_cast<std::time_t>(secs));
}

std::string relativeTime(std::string_view iso, std::chrono::system_clock::time_point now) {
    const auto t = parseIsoTime(iso);
    if (!t) {
        return {};
    }
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(now - *t).count();
    if (secs < 45) {
        return "just now";
    }
    if (secs < 3600) {
        return fmt::format("{} min ago", std::max<long long>(1, (secs + 30) / 60));
    }
    if (secs < 24 * 3600) {
        return fmt::format("{} h ago", secs / 3600);
    }
    if (secs < 48 * 3600) {
        return "yesterday";
    }
    if (secs < 7 * 24 * 3600) {
        return fmt::format("{} days ago", secs / (24 * 3600));
    }
    const std::time_t tt = std::chrono::system_clock::to_time_t(*t);
    std::tm local{};
    localtime_r(&tt, &local);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%d %b %Y", &local);
    return buf[0] == '0' ? std::string(buf + 1) : std::string(buf);
}

// ---- the thread --------------------------------------------------------------------------------------------------

namespace {

std::string trimmed(std::string_view text) {
    std::size_t a = 0;
    std::size_t b = text.size();
    while (a < b && std::isspace(static_cast<unsigned char>(text[a])) != 0) {
        ++a;
    }
    while (b > a && std::isspace(static_cast<unsigned char>(text[b - 1])) != 0) {
        --b;
    }
    return std::string(text.substr(a, b - a));
}

// "Set parameter: fog.color -> 0.8"
std::string stepLine(const ai::Activity& a) {
    return a.target.empty() ? a.detail : a.detail + ": " + a.target;
}

} // namespace

namespace {

// One thing that happened in a task: the model's text, or a tool call with its started and finished records folded.
struct LiveEvent {
    bool text = false;
    bool person = false;     // ADR-3272: a text of the person's, sent while it ran (`message` is its id)
    std::string message;
    std::string state;
    bool delegation = false; // ADR-2420: an agent's row begins here (`call.delegation` is its id)
    std::string body; // text
    ai::Activity call;
    bool running = false;
    bool failed = false;
    bool dryRun = false;   // a refused dry run: the agent checking an edit, not a failure to show
    std::string error;     // what the tool said when it failed (its title when it said nothing)
    std::string failTitle; // the tool's name, for the error row
    std::size_t index = 0; // the step's position in the task's list: stable, so it keys the row
};

struct LiveEvents {
    std::vector<LiveEvent> events;                          // the orchestrator's, with a marker where each delegation began
    std::map<std::string, std::vector<LiveEvent>> delegated; // an agent's calls, by the delegation they belong to
};

void noteFailure(LiveEvent& e, const ai::Activity& a) {
    if (a.kind != ai::ActivityKind::ToolFailed) {
        return;
    }
    e.dryRun = a.dryRun;
    e.error = a.detail.empty() ? a.title : a.detail;
    e.failTitle = a.title.empty() ? std::string("A step failed") : a.title == ai::kWebReadTool ? std::string("A web page was not read") : a.title;
}

// A failure the thread shows as its own row (a refused dry run is the agent checking an edit, and stays a step).
bool isErrorRow(const LiveEvent& e) { return !e.text && !e.delegation && e.failed && !e.dryRun && !e.error.empty(); }

ThreadRow errorRowOf(const Iteration& it, const LiveEvent& e, std::size_t& failures) {
    ThreadRow r;
    r.kind = ThreadRowKind::Error;
    r.key = fmt::format("{}/fail{}", it.id, ++failures);
    r.iteration = it.id;
    r.n = it.n;
    r.title = e.failTitle;
    r.text = e.error;
    r.folded = true;
    return r;
}

LiveEvents liveEventsOf(const ai::AgentTask& task) {
    const std::vector<ai::Activity> steps = task.activities();
    LiveEvents all;
    std::vector<LiveEvent>& events = all.events;
    const std::vector<ai::TaskMessage> messages = task.messages();
    for (std::size_t i = 0; i < steps.size(); ++i) {
        const ai::Activity& a = steps[i];
        if (a.kind == ai::ActivityKind::PersonMessage) {
            const std::string id = a.data.is_object() ? a.data.value("message", std::string{}) : std::string{};
            const auto m = std::find_if(messages.begin(), messages.end(), [&](const ai::TaskMessage& t) { return t.id == id; });
            if (m == messages.end() || m->state == ai::TaskMessage::State::Returned) {
                continue; // it came back: it is with the waiting ones, or was sent again
            }
            LiveEvent e;
            e.text = true;
            e.person = true;
            e.body = m->text;
            e.message = id;
            e.state = m->state == ai::TaskMessage::State::Read        ? "Read"
                      : m->state == ai::TaskMessage::State::Delivered ? "Delivered"
                                                                      : "Sending";
            e.call = a; // its time
            e.index = i;
            events.push_back(std::move(e));
            continue;
        }
        if (a.kind == ai::ActivityKind::DelegationStarted) {
            LiveEvent e;
            e.delegation = true;
            e.call = a;
            e.index = i;
            events.push_back(std::move(e));
        } else if (!a.delegation.empty() &&
                   (a.kind == ai::ActivityKind::ToolStarted || a.kind == ai::ActivityKind::ToolCompleted ||
                    a.kind == ai::ActivityKind::ToolFailed)) {
            std::vector<LiveEvent>& mine = all.delegated[a.delegation];
            if (a.kind == ai::ActivityKind::ToolStarted) {
                LiveEvent e;
                e.call = a;
                e.running = true;
                e.index = i;
                mine.push_back(std::move(e));
            } else {
                for (LiveEvent& e : mine) {
                    if (e.running && e.call.title == a.title) {
                        e.running = false;
                        e.failed = a.kind == ai::ActivityKind::ToolFailed;
                        noteFailure(e, a);
                        e.call.target = a.target.empty() ? e.call.target : a.target;
                        e.call.mutates = a.mutates;
                        e.call.durationMs = a.durationMs;
                        break;
                    }
                }
            }
        } else if ((a.kind == ai::ActivityKind::Plan && a.title == "Plan") || a.kind == ai::ActivityKind::ModelText) {
            if (!trimmed(a.detail).empty()) {
                LiveEvent e;
                e.text = true;
                e.body = a.detail;
                e.index = i;
                events.push_back(std::move(e));
            }
        } else if (a.kind == ai::ActivityKind::ToolStarted) {
            LiveEvent e;
            e.call = a;
            e.running = true;
            e.index = i;
            events.push_back(std::move(e));
        } else if (a.kind == ai::ActivityKind::ToolCompleted || a.kind == ai::ActivityKind::ToolFailed) {
            bool matched = false;
            for (LiveEvent& e : events) {
                if (!e.text && !e.delegation && e.running && e.call.title == a.title) {
                    e.running = false;
                    e.failed = a.kind == ai::ActivityKind::ToolFailed;
                    noteFailure(e, a);
                    e.call.target = a.target.empty() ? e.call.target : a.target;
                    e.call.mutates = a.mutates;
                    e.call.durationMs = a.durationMs;
                    matched = true;
                    break;
                }
            }
            if (!matched && a.kind == ai::ActivityKind::ToolFailed) {
                // A failure whose start the steps never showed is still a failure, where it was recorded.
                LiveEvent e;
                e.call = a;
                e.failed = true;
                noteFailure(e, a);
                e.index = i;
                events.push_back(std::move(e));
            }
        }
    }
    return all;
}

} // namespace

std::vector<ThreadRow> systemCards(const Iteration& it, const std::function<std::string(const std::string&)>& label) {
    std::vector<ThreadRow> out;
    const auto row = [&](ThreadRowKind kind, std::string key, std::string text, std::string title = {},
                         std::string recovery = {}) {
        ThreadRow r;
        r.kind = kind;
        r.key = it.id + "/" + key;
        r.iteration = it.id;
        r.n = it.n;
        r.title = std::move(title);
        r.text = std::move(text);
        r.recovery = std::move(recovery);
        out.push_back(std::move(r));
    };
    const auto name = [&](const std::string& account) {
        if (account == ai::assistantWords(ai::AssistantKind::Gemini).id) {
            return std::string("your Google account");
        }
        const std::string l = label ? label(account) : std::string{};
        return l.empty() ? std::string("this account") : l;
    };
    const IterationStatus s = statusOf(it);

    // U-4: the decisions this iteration closed, each a compact row (a live iteration's and a reopened project's alike).
    for (const app::JournalDecision& d : it.decisions) {
        row(ThreadRowKind::Decision, "decision/" + d.id, closedDecisionText(d), "Decision");
    }

    if (it.task) {
        // The live task's own record: a step that failed is a card; a later success says it recovered.
        const std::vector<ai::Activity> steps = it.task->activities();
        std::size_t failures = 0;
        std::size_t budgets = 0;
        bool recoveredAfterLast = false;
        for (std::size_t i = 0; i < steps.size(); ++i) {
            const ai::Activity& a = steps[i];
            if (a.kind == ai::ActivityKind::Note && !a.success && a.title.ends_with(" budget reached")) {
                // A cap ended the iteration with what was done kept (no closing message may follow): say so.
                row(ThreadRowKind::Status, fmt::format("budget{}", ++budgets), a.title + ": " + a.detail);
            } else if (a.kind == ai::ActivityKind::ToolFailed && a.dryRun) {
                // A refused dry run is the agent checking an edit before it makes it: no card, and nothing to recover
                // from. It stays in the step list.
                continue;
            } else if (a.kind == ai::ActivityKind::ToolFailed) {
                // The failure itself is a row of `liveRows`, where it happened; here only that it happened.
                ++failures;
                recoveredAfterLast = false;
            } else if (failures > 0 && a.kind == ai::ActivityKind::ToolCompleted && a.success) {
                recoveredAfterLast = true;
            }
        }
        if (failures > 0 && (recoveredAfterLast || s == IterationStatus::Done)) {
            row(ThreadRowKind::Status, "recovered", "Recovered.");
        }
        if (claude::contextSummarised(*it.task)) {
            row(ThreadRowKind::Status, "summary",
                "Context carried as a summary: the earlier conversation could not be resumed, so the orchestrator was "
                "briefed from this project's history.");
        }
        if (const auto pause = claude::pauseOf(*it.task); pause && !it.task->finished()) {
            row(ThreadRowKind::Status, "pause",
                pause->reason == claude::Pause::Reason::Error
                    ? fmt::format("Paused: {} stopped with an error. The work so far is kept.", ai::assistantWords(pause->assistant).program)
                : pause->reason == claude::Pause::Reason::SignIn
                    ? fmt::format("Paused: {} needs to sign in again.", name(pause->account))
                    : fmt::format("Paused: {} reached its {}.", name(pause->account), limitName(pause->rateLimitType)));
        }
    }

    const bool back = rolledBack(it);
    switch (s) {
    case IterationStatus::NeedsDecision:
        row(ThreadRowKind::Status, "decision", "Waiting for your decision: Approve or Reject, above.");
        break;
    case IterationStatus::HeldDecision:
    case IterationStatus::HeldShow:
    case IterationStatus::ShowEnded:
        if (it.task) {
            if (const auto card = heldCardFor(*it.task)) {
                row(ThreadRowKind::Held, "held", card->prompt, card->title);
                out.back().card = *card;
            }
        }
        break;
    case IterationStatus::Failed: {
        std::string error = it.outcome ? it.outcome->error : std::string{};
        if (error.empty() && it.task && it.task->finished()) {
            error = it.task->outcome().error;
        }
        row(ThreadRowKind::Error, "failed", error.empty() ? std::string("The iteration failed.") : error, "Failed",
            back ? "Everything it changed was rolled back together." : "");
        break;
    }
    case IterationStatus::Stopped: {
        // What it had applied when it was stopped, from its own steps (a finished task keeps them for this run).
        std::vector<std::string> applied;
        std::size_t calls = 0;
        if (it.task) {
            const LiveEvents made = liveEventsOf(*it.task);
            const auto count = [&](const LiveEvent& e) {
                if (!e.text && !e.delegation && !e.running && !e.failed) {
                    ++calls;
                    if (e.call.mutates) {
                        applied.push_back(stepLine(e.call));
                    }
                }
            };
            for (const LiveEvent& e : made.events) {
                count(e);
            }
            for (const auto& [id, agentCalls] : made.delegated) { // what its agents had applied counts too (ADR-2420)
                for (const LiveEvent& e : agentCalls) {
                    count(e);
                }
            }
        }
        std::string text = calls > 0 ? fmt::format("Stopped after {} step{}.", calls, calls == 1 ? "" : "s")
                                     : std::string("Stopped.");
        if (!applied.empty()) {
            text += back ? " It had changed " : " It changed ";
            for (std::size_t i = 0; i < applied.size() && i < 8; ++i) {
                text += (i == 0 ? "" : "; ") + applied[i];
            }
            if (applied.size() > 8) {
                text += fmt::format("; and {} more", applied.size() - 8);
            }
            text += back ? ". All of it was rolled back." : ".";
        } else if (it.task) {
            text += " Nothing had been changed.";
        } else if (back) {
            text += " What it changed was rolled back.";
        }
        row(ThreadRowKind::Status, "stopped", std::move(text));
        break;
    }
    case IterationStatus::Declined: row(ThreadRowKind::Status, "declined", "Declined. Nothing changed."); break;
    case IterationStatus::NoOutcome:
        row(ThreadRowKind::Status, "no-outcome",
            "Studio closed before this iteration finished, so its outcome was not recorded.");
        break;
    default: break;
    }
    return out;
}


std::string durationText(double seconds) {
    const long total = static_cast<long>(std::max(0.0, seconds) + 0.5);
    if (total < 60) {
        return fmt::format("{} s", total);
    }
    return fmt::format("{} min {} s", total / 60, total % 60);
}

std::string tokensText(std::uint64_t tokens) {
    if (tokens >= 10000) {
        return fmt::format("{:.0f}k tokens", static_cast<double>(tokens) / 1000.0);
    }
    if (tokens >= 1000) {
        return fmt::format("{:.1f}k tokens", static_cast<double>(tokens) / 1000.0);
    }
    return fmt::format("{} tokens", tokens);
}

namespace {

// The row of one delegation. `calls` are its steps (empty for an iteration read from the journal), `now` the iteration's
// elapsed seconds (a running delegation counts from its start).
ThreadRow delegationRow(const Iteration& it, const DelegationView& v, const std::vector<LiveEvent>& calls, double now) {
    ThreadRow r;
    r.kind = ThreadRowKind::Delegation;
    r.key = it.id + "/deleg/" + v.toolUseId;
    r.iteration = it.id;
    r.n = it.n;
    DelegationCard& c = r.delegation;
    c.agent = v.agent;
    c.chip = agentChip(v.agent);
    c.description = v.description.empty() ? "Work for the " + agentAuthor(v.agent) : v.description;
    c.running = v.running();
    const bool back = rolledBack(it);
    const std::optional<ai::TaskHold> hold = it.task && !it.task->finished() ? it.task->hold() : std::nullopt;
    const double seconds = v.running() ? now - v.startedAt : v.endedAt - v.startedAt;
    std::string step;
    for (auto e = calls.rbegin(); e != calls.rend(); ++e) {
        if (e->running) {
            step = e->call.detail.empty() ? e->call.title : e->call.detail;
            break;
        }
    }
    if (v.running()) {
        if (hold) {
            c.state = "held";
            c.headline = hold->reason == ai::TaskHold::Reason::Decision ? "Held: decision" : "Held: show";
        } else {
            c.state = "working";
            c.headline = "Working";
            if (!step.empty()) {
                c.headline += " \xc2\xb7 " + step;
            }
            c.headline += " \xc2\xb7 " + durationText(seconds);
        }
    } else if (v.state == "failed") {
        c.state = "failed";
        c.headline = "Failed \xc2\xb7 " + durationText(seconds);
    } else if (v.state == "stopped" || back) {
        c.state = back ? "rolledback" : "stopped";
        c.headline = std::string(back ? "Rolled back" : "Stopped") + " \xc2\xb7 " + durationText(seconds);
    } else {
        c.state = "done";
        c.headline = "Done \xc2\xb7 " + durationText(seconds);
    }
    std::string stats = fmt::format("{} call{}", v.toolCalls, v.toolCalls == 1 ? "" : "s");
    if (!v.produced.empty()) {
        stats += fmt::format(" \xc2\xb7 {} file{}{}", v.produced.size(), v.produced.size() == 1 ? "" : "s",
                             v.running() ? " so far" : "");
    }
    if (v.tokens > 0) {
        stats += " \xc2\xb7 " + tokensText(v.tokens);
    }
    c.stats = stats;
    const std::size_t from = calls.size() > kVisibleSteps ? calls.size() - kVisibleSteps : 0;
    c.earlier = from;
    for (std::size_t k = from; k < calls.size(); ++k) {
        DelegationStep s;
        s.title = calls[k].call.detail.empty() ? calls[k].call.title : calls[k].call.detail;
        s.target = calls[k].call.target;
        s.running = calls[k].running;
        s.failed = calls[k].failed;
        s.undone = back && calls[k].call.mutates && !calls[k].failed && !calls[k].running;
        c.steps.push_back(std::move(s));
    }
    for (const app::JournalProduced& p : v.produced) {
        c.produced.push_back(p.path);
    }
    c.closing = v.summary;
    return r;
}

} // namespace

std::vector<ThreadRow> delegationRows(const Iteration& it, const std::vector<app::JournalMessage>& messages) {
    std::vector<ThreadRow> out;
    if (it.task) {
        return out;
    }
    for (const DelegationView& v : delegationViews(it, messages)) {
        out.push_back(delegationRow(it, v, {}, 0.0));
    }
    return out;
}

std::vector<ThreadRow> liveRows(const Iteration& it, std::string_view finalText, bool* closingShown) {
    if (closingShown != nullptr) {
        *closingShown = false;
    }
    std::vector<ThreadRow> out;
    if (!it.task) {
        return out;
    }
    const bool back = rolledBack(it);
    LiveEvents all = liveEventsOf(*it.task);
    std::vector<LiveEvent>& events = all.events;
    const std::vector<DelegationView> views = delegationViews(it);
    const double elapsed = it.task->elapsedSeconds();
    // The closing message is the journal's: when the last text block IS it, that block stands for it (the thread leaves
    // the journal's copy out), in the place it was said, so the same words are never shown twice.
    const std::string closing = trimmed(finalText);
    if (!closing.empty() && closingShown != nullptr) {
        for (std::size_t i = events.size(); i-- > 0;) {
            if (events[i].text && !events[i].person) {
                *closingShown = trimmed(events[i].body) == closing;
                break;
            }
        }
    }
    // Pass 2: rows. A long run of calls keeps its newest `kVisibleSteps` and says how many it folded.
    std::set<std::string> placedAgents;
    std::size_t failures = 0;
    std::size_t i = 0;
    while (i < events.size()) {
        if (isErrorRow(events[i])) {
            // A tool that failed: its own row, where it happened (folded; its words open on a click).
            out.push_back(errorRowOf(it, events[i], failures));
            ++i;
            continue;
        }
        if (events[i].delegation) {
            // ADR-2420: the agent's row, where the hand-off happened. Its calls are inside it, not in the thread.
            const std::string& id = events[i].call.delegation;
            const auto v = std::find_if(views.begin(), views.end(), [&](const DelegationView& d) { return d.toolUseId == id; });
            if (v != views.end() && placedAgents.insert(id).second) {
                const auto calls = all.delegated.find(id);
                out.push_back(delegationRow(it, *v, calls != all.delegated.end() ? calls->second : std::vector<LiveEvent>{}, elapsed));
                if (calls != all.delegated.end()) {
                    for (const LiveEvent& c : calls->second) {
                        if (isErrorRow(c)) {
                            out.push_back(errorRowOf(it, c, failures));
                        }
                    }
                }
            }
            ++i;
            continue;
        }
        if (events[i].text) {
            ThreadRow r;
            r.kind = events[i].person ? ThreadRowKind::Person : ThreadRowKind::Orchestrator;
            r.key = fmt::format("{}/live{}", it.id, events[i].index);
            if (events[i].person) {
                const auto id = it.said.ids.find(events[i].message);
                r.message = id != it.said.ids.end() ? id->second : std::string{};
                r.state = it.task->finished() ? std::string{} : events[i].state;
                if (const auto began = parseIsoTime(it.at)) {
                    r.at = app::journalTime(*began + std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                                         std::chrono::duration<double>(events[i].call.timestamp)));
                }
            }
            r.iteration = it.id;
            r.n = it.n;
            r.text = events[i].body;
            out.push_back(std::move(r));
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < events.size() && !events[j].text && !events[j].delegation && !isErrorRow(events[j])) {
            ++j;
        }
        const std::size_t run = j - i;
        std::size_t from = i;
        if (run > kVisibleSteps) {
            from = j - kVisibleSteps;
            ThreadRow r;
            r.kind = ThreadRowKind::Status;
            r.key = fmt::format("{}/fold{}", it.id, events[i].index);
            r.iteration = it.id;
            r.n = it.n;
            r.text = fmt::format("{} earlier step{}: Details > Steps", from - i, from - i == 1 ? "" : "s");
            out.push_back(std::move(r));
        }
        for (std::size_t k = from; k < j; ++k) {
            ThreadRow r;
            r.kind = ThreadRowKind::Activity;
            r.key = fmt::format("{}/step{}", it.id, events[k].index);
            r.iteration = it.id;
            r.n = it.n;
            r.title = events[k].call.detail.empty() ? events[k].call.title : events[k].call.detail;
            r.text = events[k].call.target;
            r.running = events[k].running;
            r.failed = events[k].failed;
            r.undone = back && events[k].call.mutates && !events[k].failed && !events[k].running;
            out.push_back(std::move(r));
        }
        i = j;
    }
    // A delegation the plane's list has but whose start the steps never showed (the list is the control plane's own): its row
    // comes last rather than not at all.
    for (const DelegationView& v : views) {
        if (placedAgents.insert(v.toolUseId).second) {
            const auto calls = all.delegated.find(v.toolUseId);
            out.push_back(delegationRow(it, v, calls != all.delegated.end() ? calls->second : std::vector<LiveEvent>{}, elapsed));
            if (calls != all.delegated.end()) {
                for (const LiveEvent& c : calls->second) {
                    if (isErrorRow(c)) {
                        out.push_back(errorRowOf(it, c, failures));
                    }
                }
            }
        }
    }
    if (statusOf(it) == IterationStatus::Working) {
        ThreadRow r;
        r.kind = ThreadRowKind::Working;
        r.key = it.id + "/working";
        r.iteration = it.id;
        r.n = it.n;
        std::string now = "Waiting for the model";
        for (std::size_t k = events.size(); k-- > 0;) {
            if (!events[k].text && !events[k].delegation && events[k].running) {
                now = stepLine(events[k].call);
                break;
            }
        }
        // ADR-2420: while agents run, the line names them ("Art: blender run \xc2\xb7 Engine: ...") and counts them.
        std::string who;
        int agents = 0;
        for (const DelegationView& v : views) {
            if (!v.running()) {
                continue;
            }
            ++agents;
            std::string step;
            if (const auto calls = all.delegated.find(v.toolUseId); calls != all.delegated.end()) {
                for (auto e = calls->second.rbegin(); e != calls->second.rend(); ++e) {
                    if (e->running) {
                        step = stepLine(e->call);
                        break;
                    }
                }
            }
            who += (who.empty() ? "" : " \xc2\xb7 ") + agentLabel(v.agent) + ": " + (step.empty() ? "working" : step);
        }
        if (agents > 0) {
            now = who;
        }
        const int calls = it.task->toolCallsSoFar();
        r.text = agents > 0 ? fmt::format("Working: {} ({} agent{}, {} step{}, {:.0f} s)", now, agents,
                                          agents == 1 ? "" : "s", calls, calls == 1 ? "" : "s", elapsed)
                            : fmt::format("Working: {} ({} step{}, {:.0f} s)", now, calls, calls == 1 ? "" : "s", elapsed);
        out.push_back(std::move(r));
    }
    return out;
}

std::vector<ThreadRow> buildThread(const ThreadInputs& in) {
    std::vector<ThreadRow> rows;
    if (in.log == nullptr) {
        return rows;
    }
    const std::vector<app::JournalMessage>& messages = in.log->messages();
    std::set<std::string> placed;
    const auto messageRow = [&](const app::JournalMessage& m, int n) {
        ThreadRow r;
        r.kind = m.role == "orchestrator" ? ThreadRowKind::Orchestrator : ThreadRowKind::Person;
        r.key = "m/" + m.id;
        r.iteration = m.iteration;
        r.n = n;
        r.text = m.text;
        r.at = m.at;
        return r;
    };
    std::string previousAccount;
    std::optional<ai::AssistantKind> previousAssistant;
    for (const Iteration& iteration : in.log->iterations()) {
        // ADR-2651: a conversation turn is chat: no section, no number; the person's words and the reply.
        const bool chat = isConversation(iteration);
        Iteration numbered = iteration;
        if (chat) {
            numbered.n = 0;
        }
        const Iteration& it = numbered;
        if (!chat) {
            ThreadRow section;
            section.kind = ThreadRowKind::Section;
            section.key = "s/" + it.id;
            section.iteration = it.id;
            section.n = it.n;
            section.title = std::string(statusLabel(statusOf(it), rolledBack(it)));
            section.at = it.at;
            rows.push_back(std::move(section));
        }

        // An account switch between iterations: the conversation carries on, on the new account.
        const bool otherAssistant = previousAssistant && *previousAssistant != it.assistant;
        if (otherAssistant || (!it.account.empty() && !previousAccount.empty() && it.account != previousAccount)) {
            const std::string l = in.accountLabel ? in.accountLabel(it.account) : std::string{};
            ThreadRow r;
            r.kind = ThreadRowKind::Status;
            r.key = it.id + "/account";
            r.iteration = it.id;
            r.n = it.n;
            r.text = otherAssistant // ADR-3400: each keeps its own conversation
                         ? fmt::format("Continues with {}, which is told what was asked and done before.", ai::assistantWords(it.assistant).name)
                         : fmt::format("Continues on {}: the account changed; the conversation carries over.",
                                       l.empty() ? std::string("another account") : l);
            rows.push_back(std::move(r));
        }
        if (!it.account.empty()) {
            previousAccount = it.account;
        }
        previousAssistant = it.assistant;

        // The notes sent with this iteration: listed under the message they went with (its first, unless they say), in the
        // order made.
        // What went with one message: its notes, and its drawings with the marked pictures (one picture once).
        struct SentWith {
            std::vector<std::string> lines;
            std::size_t drawings = 0;
            std::vector<std::string> images;
        };
        SentWith sentHere;                          // with the iteration's first message
        std::map<std::string, SentWith> sentOf;     // by message id
        if (in.notes != nullptr) {
            for (const app::JournalNote& n : *in.notes) {
                if (n.sentIn != it.id || n.status == "deleted") {
                    continue;
                }
                SentWith& w = n.sentMessage.empty() ? sentHere : sentOf[n.sentMessage];
                if (n.kind == "drawing") {
                    ++w.drawings;
                    if (!n.marked.empty() && std::find(w.images.begin(), w.images.end(), n.marked) == w.images.end()) {
                        w.images.push_back(n.marked);
                    }
                    if (!n.text.empty()) {
                        w.lines.push_back(n.text);
                    }
                    continue;
                }
                w.lines.push_back(n.text);
            }
        }
        const auto give = [](ThreadRow& r, SentWith& w) {
            if (!w.lines.empty()) {
                r.feedback = w.lines.size();
                r.feedbackLines = std::move(w.lines);
            }
            if (w.drawings > 0) {
                r.drawings = w.drawings;
                r.feedbackImages = std::move(w.images);
            }
            w = SentWith{};
        };
        const auto withOwnNotes = [&](ThreadRow r, const std::string& message) {
            if (const auto own = sentOf.find(message); own != sentOf.end()) {
                give(r, own->second);
                sentOf.erase(own);
            }
            return r;
        };
        const auto withNotes = [&](ThreadRow r) {
            give(r, sentHere);
            return r;
        };
        // The messages it was started with; the rest of the conversation inside it follows in its place (ADR-3272): from the
        // task's own steps while this run has them, else in the journal's order.
        std::size_t person = 0;
        std::vector<const app::JournalMessage*> later;
        for (const app::JournalMessage& m : messages) {
            if (m.iteration != it.id || m.role == "agent") {
                continue;
            }
            if (it.task ? m.role == "person" && person < it.said.first : m.role == "person" && later.empty()) {
                rows.push_back(withOwnNotes(withNotes(messageRow(m, it.n)), m.id));
                ++person;
            } else {
                later.push_back(&m);
            }
            placed.insert(m.id);
        }
        if (person == 0 && !it.request.empty()) {
            // A journal written before messages were: the iteration's request is the person's words.
            ThreadRow r;
            r.kind = ThreadRowKind::Person;
            r.key = "r/" + it.id;
            r.iteration = it.id;
            r.n = it.n;
            r.text = it.request;
            r.at = it.at;
            rows.push_back(withNotes(std::move(r)));
        }
        // Notices (a switch of account or of model, ADR-3082) sit after the person's message, before what the turn did.
        if (in.notices != nullptr) {
            if (const auto n = in.notices->find(it.id); n != in.notices->end()) {
                for (std::size_t i = 0; i < n->second.size(); ++i) {
                    ThreadRow r;
                    r.kind = ThreadRowKind::Status;
                    r.key = fmt::format("{}/notice{}", it.id, i);
                    r.iteration = it.id;
                    r.n = it.n;
                    r.text = n->second[i];
                    rows.push_back(std::move(r));
                }
            }
        }
        bool closingShown = false;
        {
            std::string closing;
            for (const app::JournalMessage& m : messages) {
                if (m.id == orchestratorMessageId(it.id)) {
                    closing = m.text;
                }
            }
            for (ThreadRow& live : liveRows(it, closing, &closingShown)) {
                const std::string message = live.message;
                rows.push_back(message.empty() ? std::move(live) : withOwnNotes(std::move(live), message));
            }
            // An iteration read from the journal has no live task: its agents' work is a folded row each.
            std::vector<app::JournalMessage> agentMessages;
            for (const app::JournalMessage& m : messages) {
                if (m.iteration == it.id && m.role == "agent") {
                    agentMessages.push_back(m);
                }
            }
            for (ThreadRow& d : delegationRows(it, agentMessages)) {
                rows.push_back(std::move(d));
            }
        }
        for (ThreadRow& card : systemCards(it, in.accountLabel)) {
            if (card.kind == ThreadRowKind::Status && card.key.ends_with("/recovered")) {
                // "Recovered." follows the last failure it speaks of, so the orchestrator's closing words stay last.
                std::size_t at = rows.size();
                for (std::size_t k = rows.size(); k-- > 0 && rows[k].iteration == it.id;) {
                    if (rows[k].kind == ThreadRowKind::Error && rows[k].folded) {
                        at = k + 1;
                        break;
                    }
                }
                rows.insert(rows.begin() + static_cast<std::ptrdiff_t>(at), std::move(card));
                continue;
            }
            rows.push_back(std::move(card));
        }
        for (const app::JournalMessage* m : later) {
            if (it.task ? m->id == orchestratorMessageId(it.id) && !closingShown : true) {
                rows.push_back(withOwnNotes(messageRow(*m, it.n), m->id));
            }
        }
    }
    // Messages for no iteration this log knows (an iteration record lost to a torn line), by time, at the end. An agent's
    // words belong to its delegation's row, never alone.
    for (const app::JournalMessage& m : messages) {
        if (m.role != "agent" && !placed.contains(m.id)) {
            rows.push_back(messageRow(m, 0));
        }
    }
    if (in.waiting != nullptr) {
        for (std::size_t i = 0; i < in.waiting->size(); ++i) {
            ThreadRow r;
            r.kind = ThreadRowKind::Waiting;
            r.key = fmt::format("w/{}/{}", i, (*in.waiting)[i].size());
            r.text = (*in.waiting)[i];
            rows.push_back(std::move(r));
        }
    }
    return rows;
}

const std::vector<ThreadRow>& ThreadCache::get(const ThreadInputs& in, const ThreadStamp& stamp) {
    static const std::vector<std::string> none;
    const std::vector<std::string>& waiting = in.waiting != nullptr ? *in.waiting : none;
    const bool labelled = std::all_of(labels_.begin(), labels_.end(), [&](const auto& l) {
        return in.accountLabel && in.accountLabel(l.first) == l.second;
    });
    if (builds_ > 0 && stamp == stamp_ && waiting == waiting_ && labelled) {
        return rows_;
    }
    labels_.clear();
    ThreadInputs asked = in;
    if (in.accountLabel) {
        asked.accountLabel = [this, &in](const std::string& id) {
            return labels_[id] = in.accountLabel(id);
        };
    }
    rows_ = buildThread(asked);
    stamp_ = stamp;
    waiting_ = waiting;
    ++builds_;
    return rows_;
}

// ---- text --------------------------------------------------------------------------------------------------------

std::vector<TextSpan> parseSpans(std::string_view line) {
    std::vector<TextSpan> out;
    std::string current;
    bool strong = false;
    const auto flush = [&](bool code = false) {
        if (!current.empty()) {
            out.push_back(TextSpan{std::move(current), code, strong && !code});
            current.clear();
        }
    };
    for (std::size_t i = 0; i < line.size();) {
        if (line[i] == '`') {
            const std::size_t close = line.find('`', i + 1);
            if (close != std::string_view::npos && close > i + 1) {
                flush();
                current = std::string(line.substr(i + 1, close - i - 1));
                flush(true);
                i = close + 1;
                continue;
            }
        }
        if (line.compare(i, 2, "**") == 0) {
            flush();
            strong = !strong;
            i += 2;
            continue;
        }
        current += line[i];
        ++i;
    }
    flush();
    return out;
}

std::vector<TextBlock> parseBlocks(std::string_view text) {
    std::vector<TextBlock> out;
    std::string paragraph;
    const auto endParagraph = [&] {
        if (!paragraph.empty()) {
            out.push_back(TextBlock{TextBlockKind::Paragraph, parseSpans(paragraph)});
            paragraph.clear();
        }
    };
    bool inCode = false;
    std::string code;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t nl = text.find('\n', start);
        std::string_view line = text.substr(start, nl == std::string_view::npos ? std::string_view::npos : nl - start);
        start = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        std::string_view trimmed = line;
        while (!trimmed.empty() && trimmed.front() == ' ') {
            trimmed.remove_prefix(1);
        }
        if (trimmed.starts_with("```")) {
            if (inCode) {
                out.push_back(TextBlock{TextBlockKind::Code, {TextSpan{code, true, false}}});
                code.clear();
                inCode = false;
            } else {
                endParagraph();
                inCode = true;
            }
            continue;
        }
        if (inCode) {
            code += code.empty() ? std::string(line) : "\n" + std::string(line);
            continue;
        }
        if (trimmed.empty()) {
            endParagraph();
            continue;
        }
        if (trimmed.front() == '#') {
            endParagraph();
            std::size_t h = 0;
            while (h < trimmed.size() && trimmed[h] == '#') {
                ++h;
            }
            std::string_view rest = trimmed.substr(h);
            while (!rest.empty() && rest.front() == ' ') {
                rest.remove_prefix(1);
            }
            std::vector<TextSpan> spans = parseSpans(rest);
            for (TextSpan& sp : spans) {
                sp.strong = !sp.code;
            }
            out.push_back(TextBlock{TextBlockKind::Heading, std::move(spans)});
            continue;
        }
        const bool bullet = trimmed.starts_with("- ") || trimmed.starts_with("* ") ||
                            (trimmed.size() > 2 && trimmed[0] >= '0' && trimmed[0] <= '9' &&
                             (trimmed.find(". ") == 1 || trimmed.find(". ") == 2));
        if (bullet) {
            endParagraph();
            const std::size_t skip = trimmed.find(' ') + 1;
            out.push_back(TextBlock{TextBlockKind::Bullet, parseSpans(trimmed.substr(skip))});
            continue;
        }
        paragraph += paragraph.empty() ? std::string(trimmed) : " " + std::string(trimmed);
    }
    if (inCode && !code.empty()) {
        out.push_back(TextBlock{TextBlockKind::Code, {TextSpan{code, true, false}}}); // an unclosed fence
    }
    endParagraph();
    return out;
}

// ---- the header --------------------------------------------------------------------------------------------------

HeaderState headerFor(const HeaderFacts& f) {
    HeaderState h;
    if (!f.hasPlane) {
        h.chip = "No assistant";
        h.activity = "This build has no assistant. Edit and Advanced still work by hand.";
        return h;
    }
    if (!f.configured) {
        h.chip = "Not set up";
        h.role = ChipRole::Warning;
        h.activity = f.unconfiguredReason.empty() ? std::string("The assistant is not set up yet.")
                                                  : firstLine(f.unconfiguredReason);
        return h;
    }
    if (!f.projectOpen) {
        h.chip = "No project";
        h.activity = "Open a project to start.";
        return h;
    }
    if (f.newest == nullptr) {
        h.chip = "Ready";
        h.activity = "Describe a change in the box below.";
        return h;
    }
    const Iteration& it = *f.newest;
    const IterationStatus s = statusOf(it);
    if (isConversation(it)) { // ADR-2651: a question or a remark: the orchestrator answers, no iteration
        h.chip = s == IterationStatus::Working ? "Replying" : "Ready";
        h.role = s == IterationStatus::Working ? ChipRole::Agent : ChipRole::Success;
        h.agents = s == IterationStatus::Working ? "Orchestrator replying" : "";
        h.activity = s == IterationStatus::Working ? "Answering your message." : "Ready for your next message.";
        return h;
    }
    const std::string n = fmt::format("Iteration {}", it.n);
    switch (s) {
    case IterationStatus::Working: {
        h.chip = n + " \xc2\xb7 Working";
        h.role = ChipRole::Agent;
        h.agents = "Orchestrator working";
        h.activity = "Starting...";
        std::string who;
        if (it.task) {
            // ADR-2420 (plan 5.2): while agents run, the header names each one and what it is doing.
            const LiveEvents all = liveEventsOf(*it.task);
            for (const DelegationView& v : delegationViews(it)) {
                if (!v.running()) {
                    continue;
                }
                std::string step;
                if (const auto calls = all.delegated.find(v.toolUseId); calls != all.delegated.end()) {
                    for (auto e = calls->second.rbegin(); e != calls->second.rend(); ++e) {
                        if (e->running) {
                            step = e->call.detail.empty() ? e->call.title : e->call.detail;
                            break;
                        }
                    }
                }
                who += (who.empty() ? "" : " \xc2\xb7 ") + agentLabel(v.agent) + ": " +
                       (step.empty() ? std::string("working") : step) + " " +
                       durationText(it.task->elapsedSeconds() - v.startedAt);
            }
        }
        if (it.task) {
            const std::vector<ai::Activity> steps = visibleSteps(it.task->activities());
            for (auto a = steps.rbegin(); a != steps.rend(); ++a) {
                if (a->kind == ai::ActivityKind::ToolStarted || a->kind == ai::ActivityKind::ToolCompleted ||
                    a->kind == ai::ActivityKind::ModelText || a->kind == ai::ActivityKind::Plan ||
                    a->kind == ai::ActivityKind::ToolFailed) {
                    h.activity = firstLine(a->detail.empty() ? a->title
                                                             : (a->kind == ai::ActivityKind::ModelText ||
                                                                a->kind == ai::ActivityKind::Plan)
                                                                   ? a->detail
                                                                   : a->title + ": " + a->detail);
                    break;
                }
            }
        }
        if (!who.empty()) {
            h.activity = who;
            h.agents.clear();
        }
        break;
    }
    case IterationStatus::NeedsDecision:
        h.chip = "Needs your decision";
        h.role = ChipRole::Waiting;
        h.decision = true;
        h.activity = "The orchestrator proposes a plan. Nothing changes until you approve it.";
        break;
    case IterationStatus::HeldDecision:
    case IterationStatus::HeldShow:
    case IterationStatus::ShowEnded: {
        const std::optional<HeldCard> card = it.task ? heldCardFor(*it.task) : std::nullopt;
        h.chip = std::string(statusLabel(s, false));
        h.role = s == IterationStatus::HeldShow ? ChipRole::Held : ChipRole::Waiting;
        h.agents = "Orchestrator held";
        h.activity = !card                              ? std::string("The orchestrator is held.")
                     : card->kind == HeldKind::Decision ? std::string("Answer in the thread to go on.")
                     : card->kind == HeldKind::Show     ? std::string("Changes wait until the show ends.")
                                                        : std::string("Resume in the thread, or stop.");
        break;
    }
    case IterationStatus::Paused: {
        const bool signIn = f.pause && f.pause->reason == claude::Pause::Reason::SignIn;
        const bool failed = f.pause && f.pause->reason == claude::Pause::Reason::Error;
        h.chip = signIn ? "Sign-in needed" : failed ? "Paused: error" : "Paused: usage limit";
        h.role = ChipRole::Held;
        h.agents = "Orchestrator paused";
        h.activity = signIn ? fmt::format("Sign in again under {}, then resume. Nothing is lost.", ai::assistantWords(f.pause->assistant).settings)
                     : failed ? "The work so far is kept. Resume, or stop and keep or undo it."
                            : (f.pause && !f.pause->message.empty() ? firstLine(f.pause->message)
                                                                    : std::string("The account reached its limit."));
        break;
    }
    case IterationStatus::Done:
        h.chip = n + " \xc2\xb7 Done";
        h.role = ChipRole::Success;
        h.activity = "Ready for your next message.";
        break;
    case IterationStatus::Failed:
        h.chip = n + " \xc2\xb7 Failed";
        h.role = ChipRole::Error;
        h.activity = it.outcome && !it.outcome->error.empty() ? firstLine(it.outcome->error)
                                                             : std::string("The iteration failed.");
        break;
    case IterationStatus::Stopped:
    case IterationStatus::Declined:
        h.chip = n + " \xc2\xb7 " + std::string(statusLabel(s, rolledBack(it)));
        h.activity = "Ready for your next message.";
        break;
    case IterationStatus::NoOutcome:
        h.chip = n + " \xc2\xb7 No outcome";
        h.role = ChipRole::Warning;
        h.activity = "Studio closed before it finished.";
        break;
    }
    return h;
}

// ---- the list ----------------------------------------------------------------------------------------------------

float rowLayoutHeight(bool measuredBefore, float measuredHeight, float estimate) {
    return measuredBefore && measuredHeight > 0.0f ? measuredHeight : estimate;
}

RowWindow visibleRows(const std::vector<float>& heights, float spacing, float scrollY, float viewH) {
    RowWindow w;
    float y = 0.0f;
    bool found = false;
    for (std::size_t i = 0; i < heights.size(); ++i) {
        const float bottom = y + heights[i];
        if (!found && bottom > scrollY) {
            w.first = i;
            w.top = y;
            found = true;
        }
        if (found && y < scrollY + viewH) {
            w.last = i + 1;
        }
        y = bottom + spacing;
    }
    w.total = heights.empty() ? 0.0f : y - spacing;
    if (!found) {
        w.first = w.last = heights.size();
        w.top = w.total;
    }
    return w;
}

// ---- the limit banner --------------------------------------------------------------------------------------------

std::string limitName(std::string_view type) {
    if (type.starts_with("seven_day")) {
        return "weekly limit";
    }
    if (type.starts_with("five_hour")) {
        return "5-hour limit";
    }
    return "usage limit";
}

std::string resetText(double epochSeconds, std::chrono::system_clock::time_point now, bool utc) {
    const std::time_t t = static_cast<std::time_t>(epochSeconds);
    std::tm tm{};
    if (utc) {
        gmtime_r(&t, &tm);
    } else {
        localtime_r(&t, &tm);
    }
    const double ahead = epochSeconds - static_cast<double>(std::chrono::system_clock::to_time_t(now));
    char buf[32];
    std::strftime(buf, sizeof(buf), ahead >= 0.0 && ahead < 6.5 * 24 * 3600 ? "%a %H:%M" : "%d %b %H:%M", &tm);
    return buf[0] == '0' ? std::string(buf + 1) : std::string(buf);
}

LimitBanner limitBannerFor(const std::optional<claude::Pause>& pause, const std::vector<AccountChoice>& accounts,
                           bool showActive, const std::function<std::string(double)>& reset) {
    LimitBanner b;
    if (!pause) {
        return b;
    }
    b.shown = true;
    const bool gemini = pause->assistant == ai::AssistantKind::Gemini;
    std::string who = gemini ? "Your Google account" : "This account";
    for (const AccountChoice& a : accounts) {
        if (a.id == pause->account && !a.label.empty()) {
            who = a.label;
        }
    }
    if (pause->reason == claude::Pause::Reason::SignIn) {
        b.title = fmt::format("{} needs to sign in again.", who);
    } else if (pause->reason == claude::Pause::Reason::Error) {
        b.title = fmt::format("{} stopped with an error. The work so far is kept.", ai::assistantWords(pause->assistant).program);
    } else {
        const std::string when = pause->resetsAt && reset ? reset(*pause->resetsAt) : std::string{};
        b.title = fmt::format("{} reached its {}{}.", who, limitName(pause->rateLimitType),
                              when.empty() ? std::string{} : " (resets " + when + ")");
    }
    b.detail = firstLine(pause->message);
    if (!pause->cutOff.empty()) {
        std::string calls;
        for (std::size_t i = 0; i < pause->cutOff.size() && i < 4; ++i) {
            calls += (i == 0 ? "" : ", ") + pause->cutOff[i];
        }
        if (pause->cutOff.size() > 4) {
            calls += fmt::format(" and {} more", pause->cutOff.size() - 4);
        }
        b.detail += (b.detail.empty() ? "" : " ") + fmt::format("Cut off: {}.", calls);
    }
    if (pause->reason == claude::Pause::Reason::Error) {
        b.resume = b.stopKeep = b.stopUndo = true;
        b.resumeEnabled = b.undoEnabled = !showActive;
        return b;
    }
    if (showActive) {
        // A show is running: nothing new starts in front of an audience. Stop keeps what is on screen.
        b.stopOnly = true;
        return b;
    }
    if (gemini) {
        // One account, and a request never moves to another assistant: the person signs in, or waits, and goes on.
        b.signIn = pause->reason == claude::Pause::Reason::SignIn;
        b.resume = b.stopKeep = b.stopUndo = true;
        return b;
    }
    for (const AccountChoice& a : accounts) {
        if (a.signedIn && a.id != pause->account) {
            b.switchTo.push_back(a);
        }
    }
    if (b.switchTo.empty()) {
        b.switchReason = "No other account is signed in";
    }
    if (pause->reason == claude::Pause::Reason::SignIn) {
        b.signIn = true;
        b.resume = true;
    }
    b.stopKeep = true;
    b.stopUndo = true;
    return b;
}

bool rowCopyable(const ThreadRow& row) {
    return row.kind != ThreadRowKind::Section;
}

std::string rowText(const ThreadRow& row) {
    if (row.kind == ThreadRowKind::Error) {
        return row.title.empty() ? row.text : row.title + ": " + row.text;
    }
    return row.text;
}

std::string conversationText(const std::vector<ThreadRow>& rows) {
    std::string out;
    for (const ThreadRow& row : rows) {
        if (!out.empty()) {
            out += "\n\n";
        }
        switch (row.kind) {
        case ThreadRowKind::Section:
            out += "--- Iteration " + std::to_string(row.n) + (row.title.empty() ? "" : " (" + row.title + ")") + " ---";
            break;
        case ThreadRowKind::Person: out += "You: " + row.text; break;
        case ThreadRowKind::Waiting: out += "You (waiting): " + row.text; break;
        case ThreadRowKind::Orchestrator: out += "Orchestrator: " + row.text; break;
        case ThreadRowKind::Error: out += "Error: " + rowText(row); break;
        case ThreadRowKind::Status: out += "[" + row.text + "]"; break;
        case ThreadRowKind::Activity:
            out += "  - " + row.title + (row.text.empty() ? "" : ": " + row.text) +
                   (row.failed ? " (failed)" : row.undone ? " (rolled back)" : "");
            break;
        case ThreadRowKind::Working: out += "[" + row.text + "]"; break;
        case ThreadRowKind::Decision: out += "[" + row.text + "]"; break;
        case ThreadRowKind::Held: out += "[" + row.title + ": " + row.text + "]"; break;
        case ThreadRowKind::Delegation: {
            const DelegationCard& d = row.delegation;
            out += agentAuthor(d.agent) + ": " + d.description + " (" + d.headline + "; " + d.stats + ")";
            for (const DelegationStep& s : d.steps) {
                out += "\n  - " + s.title + (s.target.empty() ? "" : ": " + s.target) +
                       (s.failed ? " (failed)" : s.undone ? " (rolled back)" : "");
            }
            for (const std::string& f : d.produced) {
                out += "\n  + " + f;
            }
            if (!d.closing.empty()) {
                out += "\n  " + agentAuthor(d.agent) + ": " + d.closing;
            }
            break;
        }
        }
    }
    return out;
}

std::string blockPlainText(const TextBlock& block) {
    std::string out;
    for (const TextSpan& sp : block.spans) {
        out += sp.text;
    }
    return out;
}

bool threadFollows(float scrollY, float scrollMax, bool justSent) {
    return justSent || scrollY >= scrollMax - 4.0f;
}

float composerBoxHeight(float contentHeight, float lineHeight, float padY, float panelHeight, int maxLines,
                        float maxFraction) {
    const float least = lineHeight + padY * 2.0f;
    const float most = std::max(least, std::min(lineHeight * static_cast<float>(maxLines) + padY * 2.0f, panelHeight * maxFraction));
    return std::clamp(contentHeight + padY * 2.0f, least, most);
}

} // namespace avgen::ui::workspace
