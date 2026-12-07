#include "ui/workspace/create_thread_logic.hpp"

#include "ai/control_plane.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <ctime>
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
    std::tm t{};
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    t.tm_sec = se;
    const std::time_t secs = ::timegm(&t) - offset;
    return std::chrono::system_clock::from_time_t(secs);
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
    std::string body; // text
    ai::Activity call;
    bool running = false;
    bool failed = false;
    std::size_t index = 0; // the step's position in the task's list: stable, so it keys the row
};

std::vector<LiveEvent> liveEventsOf(const ai::AgentTask& task) {
    const std::vector<ai::Activity> steps = task.activities();
    std::vector<LiveEvent> events;
    for (std::size_t i = 0; i < steps.size(); ++i) {
        const ai::Activity& a = steps[i];
        if ((a.kind == ai::ActivityKind::Plan && a.title == "Plan") || a.kind == ai::ActivityKind::ModelText) {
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
            for (LiveEvent& e : events) {
                if (!e.text && e.running && e.call.title == a.title) {
                    e.running = false;
                    e.failed = a.kind == ai::ActivityKind::ToolFailed;
                    e.call.target = a.target.empty() ? e.call.target : a.target;
                    e.call.mutates = a.mutates;
                    e.call.durationMs = a.durationMs;
                    break;
                }
            }
        }
    }
    return events;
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
            } else if (a.kind == ai::ActivityKind::ToolFailed) {
                ++failures;
                recoveredAfterLast = false;
                row(ThreadRowKind::Error, fmt::format("fail{}", failures), a.detail.empty() ? a.title : a.detail,
                    a.title.empty() ? std::string("A step failed") : a.title);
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
                pause->reason == claude::Pause::Reason::SignIn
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
            for (const LiveEvent& e : liveEventsOf(*it.task)) {
                if (!e.text && !e.running && !e.failed) {
                    ++calls;
                    if (e.call.mutates) {
                        applied.push_back(stepLine(e.call));
                    }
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


std::vector<ThreadRow> liveRows(const Iteration& it, std::string_view finalText, bool* closingShown) {
    if (closingShown != nullptr) {
        *closingShown = false;
    }
    std::vector<ThreadRow> out;
    if (!it.task) {
        return out;
    }
    const bool back = rolledBack(it);
    std::vector<LiveEvent> events = liveEventsOf(*it.task);
    // The closing message is the journal's: when the last text block IS it, that block stands for it (the thread leaves
    // the journal's copy out), in the place it was said, so the same words are never shown twice.
    const std::string closing = trimmed(finalText);
    if (!closing.empty() && closingShown != nullptr) {
        for (std::size_t i = events.size(); i-- > 0;) {
            if (events[i].text) {
                *closingShown = trimmed(events[i].body) == closing;
                break;
            }
        }
    }
    // Pass 2: rows. A long run of calls keeps its newest `kVisibleSteps` and says how many it folded.
    std::size_t i = 0;
    while (i < events.size()) {
        if (events[i].text) {
            ThreadRow r;
            r.kind = ThreadRowKind::Orchestrator;
            r.key = fmt::format("{}/live{}", it.id, events[i].index);
            r.iteration = it.id;
            r.n = it.n;
            r.text = events[i].body;
            out.push_back(std::move(r));
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < events.size() && !events[j].text) {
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
    if (statusOf(it) == IterationStatus::Working) {
        ThreadRow r;
        r.kind = ThreadRowKind::Working;
        r.key = it.id + "/working";
        r.iteration = it.id;
        r.n = it.n;
        std::string now = "Waiting for the model";
        for (std::size_t k = events.size(); k-- > 0;) {
            if (!events[k].text && events[k].running) {
                now = stepLine(events[k].call);
                break;
            }
        }
        const int calls = it.task->toolCallsSoFar();
        r.text = fmt::format("Working: {} ({} step{}, {:.0f} s)", now, calls, calls == 1 ? "" : "s",
                             it.task->elapsedSeconds());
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
    for (const Iteration& it : in.log->iterations()) {
        ThreadRow section;
        section.kind = ThreadRowKind::Section;
        section.key = "s/" + it.id;
        section.iteration = it.id;
        section.n = it.n;
        section.title = std::string(statusLabel(statusOf(it), rolledBack(it)));
        section.at = it.at;
        rows.push_back(std::move(section));

        // An account switch between iterations: the conversation carries on, on the new account.
        if (!it.account.empty() && !previousAccount.empty() && it.account != previousAccount) {
            const std::string l = in.accountLabel ? in.accountLabel(it.account) : std::string{};
            ThreadRow r;
            r.kind = ThreadRowKind::Status;
            r.key = it.id + "/account";
            r.iteration = it.id;
            r.n = it.n;
            r.text = fmt::format("Continues on {}: the account changed; the conversation carries over.",
                                 l.empty() ? std::string("another account") : l);
            rows.push_back(std::move(r));
        }
        if (!it.account.empty()) {
            previousAccount = it.account;
        }

        bool person = false;
        for (const app::JournalMessage& m : messages) {
            if (m.iteration == it.id && m.role == "person") {
                rows.push_back(messageRow(m, it.n));
                placed.insert(m.id);
                person = true;
            }
        }
        if (!person && !it.request.empty()) {
            // A journal written before messages were: the iteration's request is the person's words.
            ThreadRow r;
            r.kind = ThreadRowKind::Person;
            r.key = "r/" + it.id;
            r.iteration = it.id;
            r.n = it.n;
            r.text = it.request;
            r.at = it.at;
            rows.push_back(std::move(r));
        }
        bool closingShown = false;
        {
            std::string closing;
            for (const app::JournalMessage& m : messages) {
                if (m.iteration == it.id && m.role == "orchestrator") {
                    closing = m.text;
                }
            }
            for (ThreadRow& live : liveRows(it, closing, &closingShown)) {
                rows.push_back(std::move(live));
            }
        }
        for (ThreadRow& card : systemCards(it, in.accountLabel)) {
            rows.push_back(std::move(card));
        }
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
        for (const app::JournalMessage& m : messages) {
            if (m.iteration == it.id && m.role == "orchestrator") {
                if (!closingShown) {
                    rows.push_back(messageRow(m, it.n));
                }
                placed.insert(m.id);
            }
        }
    }
    // Messages for no iteration this log knows (an iteration record lost to a torn line), by time, at the end.
    for (const app::JournalMessage& m : messages) {
        if (!placed.contains(m.id)) {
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
    const std::string n = fmt::format("Iteration {}", it.n);
    switch (s) {
    case IterationStatus::Working: {
        h.chip = n + " \xc2\xb7 Working";
        h.role = ChipRole::Agent;
        h.agents = "Orchestrator working";
        h.activity = "Starting...";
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
        h.chip = signIn ? "Sign-in needed" : "Paused: usage limit";
        h.role = ChipRole::Held;
        h.agents = "Orchestrator paused";
        h.activity = signIn ? "Sign in again under Settings > Claude, then resume. Nothing is lost."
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
    std::string who = "This account";
    for (const AccountChoice& a : accounts) {
        if (a.id == pause->account && !a.label.empty()) {
            who = a.label;
        }
    }
    if (pause->reason == claude::Pause::Reason::SignIn) {
        b.title = fmt::format("{} needs to sign in again.", who);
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
    if (showActive) {
        // A show is running: nothing new starts in front of an audience. Stop keeps what is on screen.
        b.stopOnly = true;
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

} // namespace avgen::ui::workspace
