// C0.3 (ADR-2360): the Create thread, header and limit banner, without a window. What is checked:
//   - relative times read the journal's ISO times (fractions and offsets too) and say "just now", "4 min ago", ...;
//   - the thread is built from the journal: a section per iteration, the person's messages, the system cards (a
//     failure is an error card; Stopped, Declined and no-outcome are status lines; a live step that failed is a card
//     and a later success says "Recovered."), the orchestrator's message, then the waiting messages; an old journal
//     with no messages shows the request as the person's;
//   - an account switch between iterations is a status line; the feedback slot is 0 (notes are C1);
//   - the orchestrator's text: headings, lists, code blocks and code spans only;
//   - the header maps each state to one chip, one activity line and Approve/Reject only while a decision waits;
//   - the virtualised list shows exactly the rows inside the view;
//   - the limit banner offers Switch and resume (other signed-in accounts), Stop and keep, Stop and undo, and during a
//     show only Stop; a sign-in pause offers Sign in again and Resume;
//   - the usage meter's words come from Claude Code's report, and with no seam nothing is drawn.

#include "ui/workspace/create_thread_logic.hpp"

#include "ai/control_plane.hpp"
#include "ui/shell/usage_meter_logic.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <set>

using namespace avgen;
using namespace avgen::ui::workspace;

namespace {

std::chrono::system_clock::time_point at(const char* iso) { return *parseIsoTime(iso); }

app::JournalMessage message(std::string iteration, std::string role, std::string text, int k = 1) {
    app::JournalMessage m;
    m.iteration = iteration;
    m.id = role == "person" ? personMessageId(iteration, static_cast<std::size_t>(k)) : orchestratorMessageId(iteration);
    m.role = std::move(role);
    m.text = std::move(text);
    m.at = "2026-11-30T10:00:00Z";
    return m;
}

app::JournalIteration journalIteration(std::string id, int n, std::string request, std::optional<std::string> state,
                                       std::string error = {}, bool rolledBack = false) {
    app::JournalIteration it;
    it.id = std::move(id);
    it.n = n;
    it.request = std::move(request);
    it.at = "2026-11-30T10:00:00Z";
    if (state) {
        app::JournalOutcome o;
        o.iteration = it.id;
        o.state = *state;
        o.error = std::move(error);
        o.rolledBack = rolledBack;
        o.at = "2026-11-30T10:01:00Z";
        it.outcome = o;
    }
    return it;
}

std::vector<ThreadRowKind> kinds(const std::vector<ThreadRow>& rows) {
    std::vector<ThreadRowKind> out;
    for (const ThreadRow& r : rows) {
        out.push_back(r.kind);
    }
    return out;
}

} // namespace

TEST_CASE("Relative times read the journal's ISO times", "[ui][create][thread]") {
    const auto now = at("2026-11-30T12:00:00Z");
    CHECK(relativeTime("2026-11-30T11:59:40Z", now) == "just now");
    CHECK(relativeTime("2026-11-30T11:56:00Z", now) == "4 min ago");
    CHECK(relativeTime("2026-11-30T09:00:00Z", now) == "3 h ago");
    CHECK(relativeTime("2026-11-29T08:00:00Z", now) == "yesterday");
    CHECK(relativeTime("2026-11-25T12:00:00Z", now) == "5 days ago");
    CHECK_FALSE(relativeTime("2026-10-01T12:00:00Z", now).empty()); // a date
    CHECK(relativeTime("not a time", now).empty());
    CHECK(relativeTime("", now).empty());
    // Fractions and offsets (a job's `created`).
    CHECK(parseIsoTime("2026-11-30T11:56:00.123Z") == at("2026-11-30T11:56:00Z"));
    CHECK(parseIsoTime("2026-11-30T06:56:00-05:00") == at("2026-11-30T11:56:00Z"));
}

TEST_CASE("The thread is built from the journal: sections, messages, system cards, then the waiting messages",
          "[ui][create][thread]") {
    app::JournalState journal;
    journal.iterations.push_back(journalIteration("s-0/task-1", 1, "Make the fog breathe", std::string("completed")));
    journal.iterations.back().outcome->changedTargets = {"scene/volumeDensity"}; // work, not conversation (ADR-2651)
    journal.iterations.push_back(journalIteration("s-0/task-2", 2, "Add a camera push", std::string("failed"),
                                                  "the render job failed: out of memory", true));
    journal.iterations.push_back(journalIteration("s-0/task-3", 3, "old request, no message records", std::nullopt));
    journal.iterations.push_back(journalIteration("s-0/task-4", 4, "stop that", std::string("cancelled"), "", true));
    journal.messages.push_back(message("s-0/task-1", "person", "Make the fog breathe"));
    journal.messages.push_back(message("s-0/task-1", "orchestrator", "I routed the **bass** to `scene/volumeDensity`."));
    journal.messages.push_back(message("s-0/task-2", "person", "Add a camera push"));
    journal.messages.push_back(message("s-0/task-2", "person", "and make it slow", 2));
    journal.messages.push_back(message("s-0/task-4", "person", "stop that"));

    IterationLog log;
    log.reset(journal, "s-1");
    const std::vector<std::string> waiting{"then warmer light"};
    ThreadInputs in;
    in.log = &log;
    in.waiting = &waiting;
    const std::vector<ThreadRow> rows = buildThread(in);

    using K = ThreadRowKind;
    CHECK(kinds(rows) == std::vector<K>{K::Section, K::Person, K::Orchestrator,       // 1: done
                                        K::Section, K::Person, K::Person, K::Error,   // 2: failed, rolled back
                                        K::Section, K::Person, K::Status,             // 3: no outcome, request shown
                                        K::Section, K::Person, K::Status,             // 4: stopped
                                        K::Waiting});
    CHECK(rows[0].n == 1);
    CHECK(rows[0].title == "Done");
    CHECK(rows[2].text == "I routed the **bass** to `scene/volumeDensity`."); // verbatim
    CHECK(rows[6].title == "Failed");
    CHECK(rows[6].text == "the render job failed: out of memory");
    CHECK(rows[6].recovery.find("rolled back") != std::string::npos);
    CHECK(rows[8].text == "old request, no message records");
    CHECK(rows[9].text.find("outcome was not recorded") != std::string::npos);
    CHECK(rows[12].text == "Stopped. What it changed was rolled back.");
    CHECK(rows[13].text == "then warmer light");
    for (const ThreadRow& r : rows) {
        CHECK(r.feedback == 0); // notes arrive in C1: the slot draws nothing
        CHECK_FALSE(r.key.empty());
    }
    // Keys are unique (the view caches heights by them).
    std::set<std::string> keys;
    for (const ThreadRow& r : rows) {
        keys.insert(r.key);
    }
    CHECK(keys.size() == rows.size());
}

TEST_CASE("A live step that failed is a folded row where it happened, and a later success says it recovered", "[ui][create][thread]") {
    Iteration it;
    it.id = "s-1/task-1";
    it.n = 1;
    it.request = "build the shader";
    it.task = std::make_shared<ai::AgentTask>("build the shader");
    it.task->setState(ai::TaskState::ExecutingTools);
    ai::Activity failed;
    failed.kind = ai::ActivityKind::ToolFailed;
    failed.title = "shader.compile";
    failed.detail = "wave.wgsl:41 unknown identifier `phaseOffset`";
    failed.success = false;
    it.task->append(failed);
    // The failure is a row of the live events, where it happened (folded); the system cards say only that it recovered.
    std::vector<ThreadRow> cards = liveRows(it, "");
    REQUIRE(cards.size() == 2); // the failure, then "Working" (the task still runs)
    CHECK(cards[0].kind == ThreadRowKind::Error);
    CHECK(cards[0].folded);
    CHECK(cards[0].title == "shader.compile");
    CHECK(cards[0].text == failed.detail);
    CHECK(cards[1].kind == ThreadRowKind::Working);
    CHECK(systemCards(it, {}).empty());

    ai::Activity ok;
    ok.kind = ai::ActivityKind::ToolCompleted;
    ok.title = "shader.compile";
    it.task->append(ok);
    cards = systemCards(it, {});
    REQUIRE(cards.size() == 1);
    CHECK(cards[0].kind == ThreadRowKind::Status);
    CHECK(cards[0].text == "Recovered.");
}

TEST_CASE("An account switch between iterations is a status line", "[ui][create][thread]") {
    app::JournalState journal;
    IterationLog log;
    log.reset(journal, "s-1");
    log.setAccount("acc-a");
    // Both turns are changing something (ADR-2651: a turn that has changed nothing yet is chat, with no number).
    ai::Activity change;
    change.kind = ai::ActivityKind::ToolStarted;
    change.title = "parameter.set";
    change.mutates = true;
    auto t1 = std::make_shared<ai::AgentTask>("one");
    t1->setState(ai::TaskState::ExecutingTools);
    t1->append(change);
    (void)log.sync({t1}, "2026-11-30T10:00:00Z");
    log.setAccount("acc-b");
    auto t2 = std::make_shared<ai::AgentTask>("two");
    t2->setState(ai::TaskState::ExecutingTools);
    t2->append(change);
    (void)log.sync({t1, t2}, "2026-11-30T10:05:00Z");
    ThreadInputs in;
    in.log = &log;
    in.accountLabel = [](const std::string& id) { return id == "acc-b" ? std::string("Personal") : std::string{}; };
    const std::vector<ThreadRow> rows = buildThread(in);
    bool found = false;
    for (const ThreadRow& r : rows) {
        if (r.kind == ThreadRowKind::Status && r.text.find("Continues on Personal") == 0) {
            found = true;
            CHECK(r.n == 2);
        }
    }
    CHECK(found);
}

TEST_CASE("The orchestrator's text: headings, lists, code blocks and code spans only", "[ui][create][thread]") {
    const auto blocks = parseBlocks("## What I changed\n"
                                    "I set the **fog** and the `bloom`.\n"
                                    "It now breathes.\n"
                                    "\n"
                                    "- the fog\n"
                                    "* the light\n"
                                    "1. first\n"
                                    "```\n"
                                    "audio.bass -> scene/volumeDensity\n"
                                    "```\n");
    REQUIRE(blocks.size() == 6);
    CHECK(blocks[0].kind == TextBlockKind::Heading);
    CHECK(blocks[0].spans[0].text == "What I changed");
    CHECK(blocks[0].spans[0].strong);
    CHECK(blocks[1].kind == TextBlockKind::Paragraph); // two lines join into one paragraph
    REQUIRE(blocks[1].spans.size() == 5);
    CHECK(blocks[1].spans[1].text == "fog");
    CHECK(blocks[1].spans[1].strong);
    CHECK(blocks[1].spans[3].text == "bloom");
    CHECK(blocks[1].spans[3].code);
    CHECK(blocks[1].spans[4].text == ". It now breathes.");
    CHECK(blocks[2].kind == TextBlockKind::Bullet);
    CHECK(blocks[3].kind == TextBlockKind::Bullet);
    CHECK(blocks[4].kind == TextBlockKind::Bullet);
    CHECK(blocks[4].spans[0].text == "first");
    CHECK(blocks[5].kind == TextBlockKind::Code);
    CHECK(blocks[5].spans[0].text == "audio.bass -> scene/volumeDensity");
    // An unclosed backtick is text.
    const auto spans = parseSpans("a ` b");
    REQUIRE(spans.size() == 1);
    CHECK(spans[0].text == "a ` b");
}

TEST_CASE("The header maps the state to one chip, one line, and Approve/Reject only while a decision waits",
          "[ui][create][thread]") {
    HeaderFacts f;
    f.hasPlane = false;
    CHECK(headerFor(f).chip == "No assistant");
    f.hasPlane = true;
    f.unconfiguredReason = "Sign in to a Claude account first.\nMore.";
    HeaderState h = headerFor(f);
    CHECK(h.chip == "Not set up");
    CHECK(h.activity == "Sign in to a Claude account first.");
    f.configured = true;
    CHECK(headerFor(f).chip == "No project");
    f.projectOpen = true;
    CHECK(headerFor(f).chip == "Ready");

    Iteration it;
    it.id = "s-1/task-1";
    it.n = 3;
    it.task = std::make_shared<ai::AgentTask>("fog");
    it.task->setState(ai::TaskState::ExecutingTools);
    ai::Activity step;
    step.kind = ai::ActivityKind::ToolStarted;
    step.title = "parameter.set";
    step.detail = "scene/volumeDensity";
    step.mutates = true; // a change: this turn is work, not chat (ADR-2651)
    it.task->append(step);
    f.newest = &it;
    h = headerFor(f);
    CHECK(h.chip == "Iteration 3 \xc2\xb7 Working");
    CHECK(h.role == ChipRole::Agent);
    CHECK(h.activity == "parameter.set: scene/volumeDensity");
    CHECK(h.agents == "Orchestrator working");
    CHECK_FALSE(h.decision);

    it.task->setState(ai::TaskState::AwaitingApproval);
    h = headerFor(f);
    CHECK(h.decision);
    CHECK(h.role == ChipRole::Waiting);

    Iteration done;
    done.n = 4;
    app::JournalOutcome o;
    o.state = "failed";
    o.error = "the render failed\nstack";
    done.outcome = o;
    f.newest = &done;
    h = headerFor(f);
    CHECK(h.chip == "Iteration 4 \xc2\xb7 Failed");
    CHECK(h.role == ChipRole::Error);
    CHECK(h.activity == "the render failed");
    CHECK_FALSE(h.decision);
    done.outcome->state = "completed";
    CHECK(headerFor(f).role == ChipRole::Success);
}

TEST_CASE("The virtualised list shows exactly the rows inside the view", "[ui][create][thread]") {
    const std::vector<float> h{20.0f, 40.0f, 20.0f, 100.0f, 20.0f};
    // tops: 0, 30, 80, 110, 220 (spacing 10); total 240
    RowWindow w = visibleRows(h, 10.0f, 0.0f, 50.0f);
    CHECK(w.first == 0);
    CHECK(w.last == 2);
    CHECK(w.top == 0.0f);
    CHECK(w.total == 240.0f);
    w = visibleRows(h, 10.0f, 75.0f, 40.0f); // 75..115: row 2 (80..100) and row 3 (110..210)
    CHECK(w.first == 2);
    CHECK(w.last == 4);
    CHECK(w.top == 80.0f);
    w = visibleRows(h, 10.0f, 500.0f, 40.0f); // past the end
    CHECK(w.first == h.size());
    CHECK(w.last == h.size());
    w = visibleRows({}, 10.0f, 0.0f, 40.0f);
    CHECK(w.total == 0.0f);
    CHECK(w.first == w.last);
}

TEST_CASE("After an error the banner always has Resume, keep and undo; during a show only keeping applies", "[ui][create][thread][adr3273]") {
    claude::Pause pause;
    pause.reason = claude::Pause::Reason::Error;
    pause.account = "acc-a";
    pause.message = "API Error: 529 overloaded\nmore";
    const std::vector<AccountChoice> accounts{{"acc-a", "Studio", true, true}, {"acc-b", "Personal", true, false}};
    for (const bool show : {false, true}) {
        const LimitBanner b = limitBannerFor(pause, accounts, show, {});
        CHECK(b.title == "Claude Code stopped with an error. The work so far is kept.");
        CHECK(b.detail == "API Error: 529 overloaded");
        CHECK(b.resume);
        CHECK(b.stopKeep);
        CHECK(b.stopUndo);
        CHECK(b.resumeEnabled == !show);
        CHECK(b.undoEnabled == !show);
        CHECK_FALSE(b.stopOnly);
        CHECK_FALSE(b.signIn);
        CHECK(b.switchTo.empty()); // it goes on with the same account
        CHECK(b.switchReason.empty());
    }
}

TEST_CASE("The limit banner offers the plan's choices, and during a show only Stop", "[ui][create][thread]") {
    CHECK_FALSE(limitBannerFor(std::nullopt, {}, false, {}).shown);
    claude::Pause pause;
    pause.account = "acc-a";
    pause.message = "You've hit your weekly limit \xc2\xb7 resets 3am (America/New_York)";
    pause.rateLimitType = "seven_day";
    pause.resetsAt = 1764558000.0;
    pause.cutOff = {"render.capture"};
    const std::vector<AccountChoice> accounts{{"acc-a", "Studio", true, true},
                                              {"acc-b", "Personal", true, false},
                                              {"acc-c", "Old", false, false}};
    const auto reset = [](double) { return std::string("Sun 03:00"); };
    LimitBanner b = limitBannerFor(pause, accounts, false, reset);
    CHECK(b.shown);
    CHECK(b.title == "Studio reached its weekly limit (resets Sun 03:00).");
    CHECK(b.detail.find("You've hit your weekly limit") == 0);
    CHECK(b.detail.find("Cut off: render.capture.") != std::string::npos);
    REQUIRE(b.switchTo.size() == 1); // signed in, and not the one that hit the limit
    CHECK(b.switchTo[0].label == "Personal");
    CHECK(b.stopKeep);
    CHECK(b.stopUndo);
    CHECK_FALSE(b.stopOnly);
    CHECK_FALSE(b.signIn);

    b = limitBannerFor(pause, {{"acc-a", "Studio", true, true}}, false, reset);
    CHECK(b.switchTo.empty());
    CHECK(b.switchReason == "No other account is signed in");

    b = limitBannerFor(pause, accounts, true, reset);
    CHECK(b.stopOnly);
    CHECK(b.switchTo.empty());
    CHECK_FALSE(b.stopKeep);
    CHECK_FALSE(b.stopUndo);

    pause.reason = claude::Pause::Reason::SignIn;
    b = limitBannerFor(pause, accounts, false, reset);
    CHECK(b.title == "Studio needs to sign in again.");
    CHECK(b.signIn);
    CHECK(b.resume);

    CHECK(limitName("seven_day_overage_included") == "weekly limit");
    CHECK(limitName("five_hour") == "5-hour limit");
    CHECK(limitName("") == "usage limit");
    const auto now = at("2026-11-27T12:00:00Z");
    CHECK(resetText(static_cast<double>(std::chrono::system_clock::to_time_t(at("2026-11-29T03:00:00Z"))), now, true) ==
          "Sun 03:00");
    CHECK(resetText(static_cast<double>(std::chrono::system_clock::to_time_t(at("2026-12-25T03:00:00Z"))), now, true) ==
          "25 Dec 03:00");
}

TEST_CASE("The usage meter says what Claude Code reported, and nothing without the seam", "[ui][create][thread]") {
    using avgen::ui::shell::AccountTone;
    using avgen::ui::shell::usageMeterFrom;
    const auto now = at("2026-11-30T12:00:00Z");
    CHECK_FALSE(usageMeterFrom(false, "acc-a", "Studio", std::nullopt, now, false).shown);
    CHECK_FALSE(usageMeterFrom(true, "", "", std::nullopt, now, false).shown);
    CHECK_FALSE(usageMeterFrom(true, "acc-a", "Studio", std::nullopt, now, true).shown); // manual-only
    auto m = usageMeterFrom(true, "acc-a", "Studio", std::nullopt, now, false);
    CHECK(m.shown);
    CHECK(m.text == "Usage");
    CHECK(m.fraction < 0.0f);
    CHECK(m.tooltip.find("no usage reported yet") != std::string::npos);

    claude::Usage u;
    u.account = "acc-a";
    u.status = "allowed";
    u.rateLimitType = "seven_day";
    u.utilization = 0.62;
    u.seenAt = "2026-11-30T11:58:00Z";
    m = usageMeterFrom(true, "acc-a", "Studio", u, now, false);
    CHECK(m.text == "Weekly 62%");
    CHECK(m.tone == AccountTone::Good);
    CHECK(m.fraction > 0.61f);
    CHECK(m.tooltip.find("Studio: 62% of its weekly limit used") == 0);
    CHECK(m.tooltip.find("2 min ago") != std::string::npos);
    u.status = "allowed_warning";
    u.utilization = 0.91;
    CHECK(usageMeterFrom(true, "acc-a", "Studio", u, now, false).tone == AccountTone::Warning);
    u.status = "rejected";
    m = usageMeterFrom(true, "acc-a", "Studio", u, now, false);
    CHECK(m.text == "Limit reached");
    CHECK(m.tone == AccountTone::Error);
    u.status = "allowed";
    u.utilization.reset();
    CHECK(usageMeterFrom(true, "acc-a", "Studio", u, now, false).text == "Weekly: OK");
}

TEST_CASE("A message's text and the whole conversation read as plain text",
          "[ui][create][thread]") {
    ThreadRow section;
    section.kind = ThreadRowKind::Section;
    section.n = 1;
    section.title = "Done";
    ThreadRow you;
    you.kind = ThreadRowKind::Person;
    you.text = "Thicken the fog";
    ThreadRow bot;
    bot.kind = ThreadRowKind::Orchestrator;
    bot.text = "I raised the density to 0.25.\n\n- fog density";
    ThreadRow err;
    err.kind = ThreadRowKind::Error;
    err.title = "set_param";
    err.text = "out of range";
    CHECK_FALSE(rowCopyable(section));
    CHECK(rowCopyable(you));
    CHECK(rowText(bot) == bot.text); // verbatim, markdown and all
    CHECK(rowText(err) == "set_param: out of range");
    const std::string all = conversationText({section, you, bot, err});
    CHECK(all.find("--- Iteration 1 (Done) ---") == 0);
    CHECK(all.find("You: Thicken the fog") != std::string::npos);
    CHECK(all.find("Orchestrator: I raised the density to 0.25.") != std::string::npos);
    CHECK(all.find("Error: set_param: out of range") != std::string::npos);
}

TEST_CASE("A message's selectable text is stable per frame and carries no markers", "[ui][create][thread]") {
    const std::string text = "Raised **fog** to `0.25`.\n\n- one\n- two\n\n```\ncode line\n```";
    const auto a = parseBlocks(text);
    const auto b = parseBlocks(text);
    REQUIRE(a.size() == b.size());
    REQUIRE(a.size() >= 3);
    for (std::size_t i = 0; i < a.size(); ++i) {
        CHECK(blockPlainText(a[i]) == blockPlainText(b[i])); // same bytes every frame: the selection holds
    }
    CHECK(blockPlainText(a[0]) == "Raised fog to 0.25.");
    CHECK(blockPlainText(a.back()).find("code line") != std::string::npos);
}

// ADR-3080: the thread follows like a chat app.
TEST_CASE("the thread follows new content at the bottom, and leaves a person who scrolled up", "[create][thread]") {
    using avgen::ui::workspace::threadFollows;
    CHECK(threadFollows(500.0f, 500.0f, false));   // at the bottom
    CHECK(threadFollows(497.0f, 500.0f, false));   // within a few points of it
    CHECK(threadFollows(0.0f, 0.0f, false));       // nothing to scroll yet
    CHECK_FALSE(threadFollows(300.0f, 500.0f, false)); // scrolled up to read
    CHECK(threadFollows(300.0f, 500.0f, true));    // the person's own message always goes to the bottom
}

TEST_CASE("the message box grows from one line to ten, or 40% of a small panel", "[create][composer]") {
    using avgen::ui::workspace::composerBoxHeight;
    const float line = 16.0f;
    const float pad = 4.0f;
    const float one = line + pad * 2.0f;
    const float ten = line * 10.0f + pad * 2.0f;
    CHECK(composerBoxHeight(0.0f, line, pad, 800.0f) == one);
    CHECK(composerBoxHeight(line, line, pad, 800.0f) == one);
    CHECK(composerBoxHeight(line * 2.0f, line, pad, 800.0f) == line * 2.0f + pad * 2.0f);
    CHECK(composerBoxHeight(line * 10.0f, line, pad, 800.0f) == ten);
    CHECK(composerBoxHeight(line * 5000.0f, line, pad, 800.0f) == ten);  // then it scrolls inside
    CHECK(composerBoxHeight(line * 5000.0f, line, pad, 2000.0f) == ten); // the same in a taller panel
    CHECK(composerBoxHeight(line * 5000.0f, line, pad, 300.0f) == 120.0f);
    CHECK(composerBoxHeight(line * 5000.0f, line, pad, 50.0f) == one);
}
