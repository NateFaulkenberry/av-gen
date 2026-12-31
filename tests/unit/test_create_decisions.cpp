// ADR-2360 (amended for C1), over ADR-2391: the Create workspace's decision cards and show-hold card, and the
// `decision` journal records behind them. What is checked:
//   - the card model: a decision's prompt, options and labels are the engine's, a destructive option is marked and is
//     never the default, the default (cancel or no) is first; a show hold, then its end, reads "Held while the show runs"
//     and "Show ended: Resume?"; Stop is offered as keep or undo, with the audience warning only while a show runs;
//   - a closed decision's compact row, and the status wording for each Held state (not the stopgap NeedsDecision);
//   - the journal's `decision` record round-trips, supersedes by id, and an older reader skips it as an unknown type;
//   - end to end, through the real control plane and the fake `claude`: a decision is raised, the card is in the thread,
//     an answer is applied and the task goes on; the closed decision is a journal record and a compact row, and a
//     reopened project's thread shows it; a show hold, the show's end and Resume; Stop with keep and with undo while Held;
//   - the Save / Discard card through a test-only flip of the lifecycle switch (the default stays off).

#include "ui/workspace/create_decision_logic.hpp"
#include "support/destructive_probe.hpp"
#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_thread_logic.hpp"

#include "ai/control_plane.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "integration/fake_claude_rig.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <thread>

#include <unistd.h>

using namespace avgen;
using namespace avgen::ui::workspace;
using Catch::Matchers::WithinAbs;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

ai::Decision saveDiscard() {
    ai::Decision d;
    d.id = "task-1/d1";
    d.kind = ai::DecisionKind::SaveDiscardCancel;
    d.prompt = "Close the project? It has unsaved changes.";
    d.options = {{"save", "Save, then continue", false}, {"discard", "Discard the changes", true}, {"cancel", "Cancel", false}};
    d.defaultOption = "cancel";
    d.tool = "project.close";
    return d;
}

ai::TaskHold decisionHold(bool showToo = false) {
    ai::TaskHold h;
    h.reason = ai::TaskHold::Reason::Decision;
    h.decision = saveDiscard();
    if (showToo) {
        h.showReasons = {"output"};
    }
    return h;
}

fs::path scratch(const char* label) {
    const fs::path p = fs::temp_directory_path() / ("avgen-c1dec-" + std::string(label) + "-" + std::to_string(::getpid()));
    fs::remove_all(p);
    fs::create_directories(p);
    return p;
}

ui::session::SessionInfoView openProject(const fs::path& folder) {
    ui::session::SessionInfoView v;
    v.project.state = "open";
    v.project.file = (folder / "project.json").string();
    v.project.folder = folder.string();
    v.project.writable = true;
    v.revisions = {1, 1, 1, false};
    v.apiLevel = 2;
    return v;
}

fake::Call setParam(std::string id, std::string path, double value) {
    return fake::Call{std::move(id), "parameter.set", json{{"path", std::move(path)}, {"value", value}}};
}

// The real plane with the fake `claude`, a Create model over a store with a project folder, and a show switch.
struct Rig {
    fs::path folder;
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    std::atomic<bool> show{false};
    ui::studio::StudioStore store;
    CreateModel model{"s-c1"};
    std::chrono::system_clock::time_point now = std::chrono::system_clock::now();

    explicit Rig(const char* label) : folder(scratch(label)), plane(engine, &jobs, options(folder)) {
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
        plane.setTransactionSink(sink.get());
        rig.apply(plane, "acc-a");
        plane.host().local().setShowState([this] {
            api::ShowState s;
            if (show.load()) {
                s.active = true;
                s.reasons = {api::ShowReason::Output};
            }
            return s;
        });
        plane.session().pump();
        model.plane = &plane;
        model.store = &store;
        store.applyInfo(openProject(folder));
        model.update(now);
    }
    ~Rig() {
        plane.shutdown();
        std::error_code ec;
        fs::remove_all(folder, ec);
    }
    static api::SessionOptions options(const fs::path& dir) {
        api::SessionOptions o = ai::studioSessionOptions();
        o.permissions.readRoots = {dir};
        o.permissions.writeRoots = {dir};
        o.extraTools.push_back(testsupport::destructiveProbeTool()); // ADR-2431: no catalogue tool is destructive and not undoable
        return o;
    }
    double param(const char* path) { return static_cast<double>(engine.params().find(path)->baseComponent(0)); }
    bool waitFor(const std::function<bool()>& condition, double seconds = 30.0) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (!condition()) {
            plane.pump();
            model.update(now);
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        plane.pump();
        model.update(now);
        return true;
    }
    bool until(const std::shared_ptr<ai::AgentTask>& t, ai::TaskState s) {
        return waitFor([&] { return t->state() == s || t->finished(); }) && t->state() == s;
    }
    std::vector<ThreadRow> thread() {
        ThreadInputs in;
        in.log = &model.log();
        std::vector<std::string> waiting = model.waiting();
        in.waiting = &waiting;
        return buildThread(in);
    }
    const ThreadRow* find(const std::vector<ThreadRow>& rows, ThreadRowKind kind) {
        for (const ThreadRow& r : rows) {
            if (r.kind == kind) {
                return &r;
            }
        }
        return nullptr;
    }
};

} // namespace

TEST_CASE("A decision card is the engine's: its prompt, its labels, the destructive option marked, cancel first",
          "[ui][decisions]") {
    const auto card = heldCardFor(decisionHold());
    REQUIRE(card);
    CHECK(card->kind == HeldKind::Decision);
    CHECK(card->title == "Waiting for you");
    CHECK(card->prompt == "Close the project? It has unsaved changes.");
    CHECK(card->decisionId == "task-1/d1");
    REQUIRE(card->options.size() == 3);
    CHECK(card->options[0].label == "Save, then continue");
    CHECK(card->options[1].id == "discard");
    CHECK(card->options[1].destructive);
    CHECK(card->options[1].dataLoss); // Discard throws the person's own work away: drawn red
    CHECK_FALSE(card->options[0].dataLoss);
    for (const HeldOption& o : card->options) {
        CHECK_FALSE((o.isDefault && o.destructive)); // the default is never a destructive option
        CHECK((o.isDefault == (o.id == "cancel")));
    }
    // There is no timeout, so nothing on the card counts down; Stop is always offered as keep or undo.
    CHECK(card->stopKeepLabel == "Keep what it did");
    CHECK(card->stopUndoLabel == "Undo now");
    CHECK_FALSE(card->showRunning);
    CHECK(card->note.empty());
    CHECK_FALSE(heldCardFor(std::optional<ai::TaskHold>{}));
}

TEST_CASE("A show hold reads Held while the show runs, then Show ended: Resume?; a decision under a show says so",
          "[ui][decisions]") {
    ai::TaskHold h;
    h.reason = ai::TaskHold::Reason::Show;
    h.showReasons = {"output"};
    h.refused = {"parameter.set", "parameter.set"};
    auto card = heldCardFor(h);
    REQUIRE(card);
    CHECK(card->kind == HeldKind::Show);
    CHECK(card->title == "Held while the show runs");
    CHECK(card->showRunning);
    CHECK_FALSE(card->canResume);
    CHECK(card->detail.find("2 changes held back: parameter.set") == 0);
    CHECK(card->stopUndoLabel == "Undo now (the audience may see a stall)");

    h.showEnded = true;
    card = heldCardFor(h);
    REQUIRE(card);
    CHECK(card->kind == HeldKind::ShowEnded);
    CHECK(card->title == "Show ended: Resume?");
    CHECK(card->canResume);
    CHECK(card->stopUndoLabel == "Undo now"); // the show is over: no audience to stall

    // Both hold: the decision's card, with the caution that an answer waits for the show.
    card = heldCardFor(decisionHold(true));
    REQUIRE(card);
    CHECK(card->kind == HeldKind::Decision);
    CHECK(card->showRunning);
    CHECK(card->note.find("not applied") != std::string::npos);
    CHECK(card->stopUndoLabel.find("audience") != std::string::npos);
}

TEST_CASE("Held has its own status wording, never the stopgap 'Needs your decision'", "[ui][decisions]") {
    CHECK(statusLabel(IterationStatus::HeldDecision, false) == "Waiting for you");
    CHECK(statusLabel(IterationStatus::HeldShow, false) == "Held while the show runs");
    CHECK(statusLabel(IterationStatus::ShowEnded, false) == "Show ended: Resume?");
    for (const IterationStatus s : {IterationStatus::HeldDecision, IterationStatus::HeldShow, IterationStatus::ShowEnded}) {
        CHECK(isHeld(s));
        CHECK_FALSE(isTerminal(s)); // the status bar still shows an agent working
        ui::studio::AgentsSlice agents;
        ui::studio::AgentTask t{"x", "#1 x", std::string(agentStateName(s, false)), "Assistant", 0};
        t.finished = isTerminal(s);
        agents.tasks.push_back(t);
        CHECK(agents.active() != nullptr);
    }
}

TEST_CASE("A closed decision is one compact row, and says what was and was not applied", "[ui][decisions]") {
    app::JournalDecision d;
    d.id = "s/task-1/d1";
    d.kind = "save_discard_cancel";
    d.prompt = "Close the project? It has unsaved changes.";
    d.options = {{"save", "Save, then continue", false}, {"discard", "Discard the changes", true}, {"cancel", "Cancel", false}};
    d.defaultOption = "cancel";
    d.answer = "cancel";
    d.answeredBy = "person";
    CHECK(closedDecisionText(d) == "Close the project? It has unsaved changes. You chose Cancel.");
    d.answer = "discard";
    d.note = "not applied: a show is running";
    CHECK(closedDecisionText(d) ==
          "Close the project? It has unsaved changes. You chose Discard the changes, but it was not applied: a show is running.");
    d.note.clear();
    d.applied = true;
    CHECK(closedDecisionText(d).find("You chose Discard the changes.") != std::string::npos);
    d.answer = "stopped";
    d.answeredBy = "stop";
    CHECK(closedDecisionText(d).ends_with("Stopped before you answered."));
}

TEST_CASE("The journal's decision record round-trips, supersedes by id, and an unknown field survives",
          "[ui][decisions][journal]") {
    ai::DecisionRecord r;
    r.decision = saveDiscard();
    r.task = "task-1";
    r.answer = "cancel";
    r.answeredBy = "person";
    r.applied = false;
    const app::JournalDecision d = journalDecisionFrom(r, "s-1/task-1", "s-1", "2026-12-07T10:00:00Z");
    CHECK(d.id == "s-1/task-1/d1");
    CHECK(d.kind == "save_discard_cancel");

    json rec = app::decisionRecord(d);
    CHECK(rec.at("v") == 1);
    CHECK(rec.at("type") == "decision");
    rec["futureField"] = 7;
    std::string text;
    const auto line = [&](const json& j) { text += j.dump() + "\n"; };
    line(app::iterationRecord(app::JournalIteration{"s-1/task-1", 1, "", "close it", "2026-12-07T10:00:00Z", {}, {}}));
    line(rec);
    app::JournalDecision later = d;
    later.answer = "discard";
    line(app::decisionRecord(later)); // the same id again: supersedes
    line(json{{"v", 1}, {"type", "decision"}, {"id", "x"}});                  // no answer: invalid, never fatal
    const app::JournalState s = app::foldJournal(text);
    REQUIRE(s.decisions.size() == 1);
    CHECK(s.decisions[0].answer == "discard");
    CHECK(s.decisions[0].iteration == "s-1/task-1");
    REQUIRE(s.decisions[0].options.size() == 3);
    CHECK(s.decisions[0].options[1].destructive);
    CHECK(s.report.invalid == 1);
    // The unknown field is kept on a re-write of the first record.
    const auto parsed = app::parseDecision(rec);
    REQUIRE(parsed);
    CHECK(app::decisionRecord(*parsed).at("futureField") == 7);
}

TEST_CASE("Create end to end: a decision is raised, the card is in the thread, the answer is applied, the task goes on, "
          "and a reopened project's thread shows the closed decision",
          "[ui][decisions][integration]") {
    Rig r("decide");
    r.rig.script({fake::Turn{"Removing it.", {fake::Call{"c1", "test.discard_work", json::object()}}},
                  fake::Turn{"Dealt with."}});
    REQUIRE(r.model.submit("discard the work", r.now));
    const auto task = r.model.log().newest()->task;
    REQUIRE(r.until(task, ai::TaskState::Held));

    // The status and the header say Waiting for you; the plane still holds the writer.
    const Iteration& it = *r.model.log().newest();
    CHECK(statusOf(it) == IterationStatus::HeldDecision);
    CHECK(r.model.composerFacts(true).taskRunning);
    CHECK(stopGate(r.model.composerFacts(false)).enabled()); // Stop stays available while Held
    REQUIRE(r.store.agents.active() != nullptr);
    CHECK(r.store.agents.active()->phase == ui::studio::AgentTask::Phase::Held);
    HeaderFacts hf;
    hf.configured = true;
    hf.projectOpen = true;
    hf.newest = &it;
    const HeaderState header = headerFor(hf);
    CHECK(header.chip == "Waiting for you");
    CHECK_FALSE(header.decision); // Approve / Reject are the Director's, not this card's

    // The card model is built from the plane's own question.
    auto rows = r.thread();
    const ThreadRow* held = r.find(rows, ThreadRowKind::Held);
    REQUIRE(held != nullptr);
    const auto pending = r.plane.pendingDecision();
    REQUIRE(pending);
    CHECK(held->card.kind == HeldKind::Decision);
    CHECK(held->card.decisionId == pending->id);
    CHECK(held->card.prompt == pending->prompt);
    REQUIRE(held->card.options.size() == pending->options.size());
    CHECK(held->card.options[0].label == pending->options[0].label);
    CHECK(held->card.options[0].destructive == pending->options[0].destructive);
    CHECK(pending->defaultOption == "no");
    for (const HeldOption& o : held->card.options) {
        CHECK((o.isDefault == (o.id == "no")));
    }
    CHECK(r.find(rows, ThreadRowKind::Decision) == nullptr); // nothing closed yet

    // The answer: the plane's, with the option's id. The task goes on and ends.
    REQUIRE(r.plane.answerDecision(held->card.decisionId, "no"));
    REQUIRE(r.until(task, ai::TaskState::Completed));
    rows = r.thread();
    CHECK(r.find(rows, ThreadRowKind::Held) == nullptr);
    const ThreadRow* closed = r.find(rows, ThreadRowKind::Decision);
    REQUIRE(closed != nullptr);
    CHECK(closed->text.find(pending->prompt) == 0);
    CHECK(closed->text.find("You chose") != std::string::npos);

    // The journal holds the closed decision, written by Studio from the plane's record.
    {
        auto read = app::readJournal(app::journalPath(r.folder));
        REQUIRE(read);
        REQUIRE(read->decisions.size() == 1);
        CHECK(read->decisions[0].id == "s-c1/" + pending->id);
        CHECK(read->decisions[0].iteration == "s-c1/" + task->id());
        CHECK(read->decisions[0].answer == "no");
        CHECK(read->decisions[0].answeredBy == "person");
        CHECK(read->decisions[0].tool == "test.discard_work");
        CHECK(read->report.skipped() == 0);
    }

    // Reopen: a fresh model over the same project folder shows the closed decision as a compact row, no card.
    CreateModel reopened("s-c2");
    ui::studio::StudioStore store2;
    reopened.plane = nullptr;
    reopened.store = &store2;
    store2.applyInfo(openProject(r.folder));
    reopened.update(r.now);
    ThreadInputs in;
    in.log = &reopened.log();
    const auto rows2 = buildThread(in);
    const ThreadRow* again = r.find(rows2, ThreadRowKind::Decision);
    REQUIRE(again != nullptr);
    CHECK(again->text == closed->text);
    CHECK(r.find(rows2, ThreadRowKind::Held) == nullptr);
}

TEST_CASE("Create end to end: the Save / Discard card, with the lifecycle tools flipped on by the test only",
          "[ui][decisions][integration]") {
    Rig r("lifecycle");
    // The default stays off (the owner's call); the test turns it on for itself.
    r.plane.setAgentMayChangeProject(true);
    {
        const api::CallResult made = r.plane.session().call("project.create", json{{"path", "a/"}, {"scene", "empty"}});
        REQUIRE(made.success);
        const api::CallResult set =
            r.plane.session().call("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 1.5}});
        REQUIRE(set.success);
    }
    r.rig.script({fake::Turn{"Closing it.", {fake::Call{"c1", "project.close", json::object()}}}, fake::Turn{"Dealt with."}});
    REQUIRE(r.model.submit("close the project", r.now));
    const auto task = r.model.log().newest()->task;
    REQUIRE(r.until(task, ai::TaskState::Held));
    const auto rows = r.thread();
    const ThreadRow* held = r.find(rows, ThreadRowKind::Held);
    REQUIRE(held != nullptr);
    REQUIRE(held->card.options.size() == 3);
    CHECK(held->card.options[0].id == "save"); // the engine's order; the view draws the default (cancel) first
    CHECK_FALSE(held->card.options[0].isDefault);
    CHECK(held->card.options[2].isDefault);
    bool destructive = false;
    for (const HeldOption& o : held->card.options) {
        if (o.id == "discard") {
            destructive = o.destructive;
        }
    }
    CHECK(destructive);
    REQUIRE(r.plane.answerDecision(held->card.decisionId, "cancel"));
    REQUIRE(r.until(task, ai::TaskState::Completed));
}

TEST_CASE("Create end to end: a show holds the task, the end of the show does not resume it, Resume does",
          "[ui][decisions][integration]") {
    Rig r("show");
    REQUIRE(r.engine.loadComposition(fs::path(AVGEN_SOURCE_DIR) / "examples" / "helix" / "helix.scene.json").has_value());
    const double brightBefore = r.param("scene/brightness");
    r.rig.script({
        fake::Turn{"Denser first.", {setParam("c1", "scene/volumeDensity", 0.3)}},
        fake::Turn{"Brighter too.", {setParam("c2", "scene/brightness", 1.7)}, "", json{{"delayMs", 1500}}},
        fake::Turn{"I was held; stopping here."},
        fake::Turn{"Continuing: brighter.", {setParam("c3", "scene/brightness", 1.9)}},
        fake::Turn{"Denser and brighter."},
    });
    REQUIRE(r.model.submit("denser and brighter", r.now));
    const auto task = r.model.log().newest()->task;
    REQUIRE(r.waitFor([&] { return r.param("scene/volumeDensity") > 0.25; }));
    r.show = true;
    REQUIRE(r.until(task, ai::TaskState::Held));
    REQUIRE(r.waitFor([&] { return task->hold() && !task->hold()->refused.empty(); }));

    CHECK(statusOf(*r.model.log().newest()) == IterationStatus::HeldShow);
    auto rows = r.thread();
    const ThreadRow* held = r.find(rows, ThreadRowKind::Held);
    REQUIRE(held != nullptr);
    CHECK(held->card.kind == HeldKind::Show);
    CHECK(held->card.title == "Held while the show runs");
    CHECK(held->card.stopUndoLabel.find("audience") != std::string::npos);
    CHECK_FALSE(r.plane.resumeCurrentTask()); // no override while the show runs

    r.show = false;
    REQUIRE(r.waitFor([&] { return task->hold() && task->hold()->showEnded; }));
    CHECK(task->state() == ai::TaskState::Held); // the show's end does not resume it
    CHECK(statusOf(*r.model.log().newest()) == IterationStatus::ShowEnded);
    rows = r.thread();
    held = r.find(rows, ThreadRowKind::Held);
    REQUIRE(held != nullptr);
    CHECK(held->card.kind == HeldKind::ShowEnded);
    CHECK(held->card.title == "Show ended: Resume?");
    CHECK(held->card.canResume);
    CHECK_THAT(r.param("scene/brightness"), WithinAbs(brightBefore, 1e-5));

    // Resume only once the turn that was held has ended and parked the task. The show's end is seen as soon as the
    // plane pumps it, but the child's first message is still playing its script (its last turn is a few messages
    // away, and on a loaded machine that is seconds): a Resume before it ends is the "model's turn is still running"
    // case, which sends nothing new, so the turn finishes with its refused write dropped and the task completes
    // without ever asking for 1.9. Measured: 1 failure in 40 runs with 24 busy loops on 12 cores; the log showed the
    // transaction committed after the first message's three turns, with no resumed turn.
    REQUIRE(r.waitFor([&] {
        for (const ai::Activity& a : task->activities()) {
            if (a.kind == ai::ActivityKind::Hold && a.data.is_object() && a.data.value("parked", false)) {
                return true;
            }
        }
        return false;
    }));
    REQUIRE(r.plane.resumeCurrentTask());
    REQUIRE(r.until(task, ai::TaskState::Completed));
    // The resumed turn's write reaches the engine through the plane's pump on this thread, and the task's state comes from
    // the child's own stream: they are two channels, so the state can be seen a pump before the value. Wait for the value
    // (pumping, bounded) instead of reading it the instant the state flips; the check itself is unchanged.
    REQUIRE(r.waitFor([&] { return std::abs(r.param("scene/brightness") - 1.9) < 1e-5; }, 10.0));
    CHECK_THAT(r.param("scene/brightness"), WithinAbs(1.9, 1e-5));
    CHECK(r.find(r.thread(), ThreadRowKind::Held) == nullptr);
    // No decision was asked, so none is recorded.
    auto read = app::readJournal(app::journalPath(r.folder));
    REQUIRE(read);
    CHECK(read->decisions.empty());
}

TEST_CASE("Create end to end: Stop from a hold keeps what was done, or undoes it", "[ui][decisions][integration]") {
    Rig r("stop");
    const double before = r.param("orb/scale");
    r.rig.script({
        fake::Turn{"Bigger.", {setParam("c1", "orb/scale", 4.0)}},
        fake::Turn{"More.", {setParam("c2", "orb/scale", 5.0)}, "", json{{"delayMs", 1500}}},
        fake::Turn{"Held."},
    });
    REQUIRE(r.model.submit("bigger", r.now));
    const auto task = r.model.log().newest()->task;
    REQUIRE(r.waitFor([&] { return r.param("orb/scale") > 3.5; }));
    r.show = true;
    REQUIRE(r.until(task, ai::TaskState::Held));
    SECTION("keep what it did") {
        REQUIRE(r.plane.stopCurrentTask(true));
        REQUIRE(r.waitFor([&] { return task->finished(); }));
        CHECK(task->state() == ai::TaskState::Completed);
        CHECK_THAT(r.param("orb/scale"), WithinAbs(4.0, 1e-5));
        CHECK(statusOf(*r.model.log().newest()) == IterationStatus::Done);
    }
    SECTION("undo now") {
        REQUIRE(r.plane.stopCurrentTask(false));
        REQUIRE(r.waitFor([&] { return task->finished(); }));
        CHECK(task->state() == ai::TaskState::Cancelled);
        CHECK(task->outcome().rolledBack);
        CHECK_THAT(r.param("orb/scale"), WithinAbs(before, 1e-5));
        CHECK(statusOf(*r.model.log().newest()) == IterationStatus::Stopped);
    }
    CHECK(r.find(r.thread(), ThreadRowKind::Held) == nullptr);
}

TEST_CASE("Stop while a decision is open is recorded as stopped, and the thread says so", "[ui][decisions][integration]") {
    Rig r("stopdecision");
    r.rig.script({fake::Turn{"Removing it.", {fake::Call{"c1", "test.discard_work", json::object()}}},
                  fake::Turn{"Dealt with."}});
    REQUIRE(r.model.submit("discard the work", r.now));
    const auto task = r.model.log().newest()->task;
    REQUIRE(r.until(task, ai::TaskState::Held));
    REQUIRE(r.plane.stopCurrentTask(true));
    REQUIRE(r.waitFor([&] { return task->finished(); }));
    REQUIRE(r.waitFor([&] { return !r.model.log().newest()->decisions.empty(); }));
    const std::vector<ThreadRow> rows = r.thread(); // kept: `find` returns a pointer into it
    const ThreadRow* closed = r.find(rows, ThreadRowKind::Decision);
    REQUIRE(closed != nullptr);
    CHECK(closed->text.ends_with("Stopped before you answered."));
}
