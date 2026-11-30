// ADR-2278/2279: the Create workspace's decisions, and its model against a real control plane. What is checked:
//   - an iteration's status follows the task's state, and the store's `agents` vocabulary treats every terminal state
//     as finished (so the status bar never shows a done iteration as working);
//   - Send, Stop and Undo iteration answer with one reason each, and Undo iteration is offered exactly while
//     `taskUndoState` says the iteration's edit is the newest;
//   - the log writes one `iteration` record per task when it first sees it and one `outcome` record when it ends,
//     copied from the task's outcome, numbering on from the journal it was given;
//   - end to end, with the fake `claude` and the real engine: the journal is written into the project folder, a
//     project switch clears the plane's finished history and rebuilds the rail from the new project's journal, and
//     coming back rebuilds the first project's rail from its journal, with nothing live left in it.

#include "ui/workspace/create_logic.hpp"

#include "ai/control_plane.hpp"
#include "integration/fake_claude_rig.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <fstream>
#include <sstream>
#include <thread>
#include <unistd.h>

using namespace avgen;
using namespace avgen::ui::workspace;
using nlohmann::json;
using avgen::ui::session::GateState;

namespace {

std::shared_ptr<ai::AgentTask> finishedTask(std::string prompt, bool success, std::vector<std::string> changed = {},
                                            std::uint64_t editState = 0, bool rolledBack = false) {
    auto t = std::make_shared<ai::AgentTask>(std::move(prompt));
    ai::TaskOutcome o;
    o.success = success;
    o.summary = success ? "done" : "stopped";
    o.error = success ? "" : "the provider failed";
    o.toolCalls = 4;
    o.iterations = 2;
    o.changedTargets = std::move(changed);
    o.editState = editState;
    o.rolledBack = rolledBack;
    o.usage.inputTokens = 100;
    o.usage.outputTokens = 20;
    t->finish(o);
    return t;
}

std::filesystem::path scratchFolder(const char* label) {
    const auto p = std::filesystem::temp_directory_path() /
                   ("avgen-create-" + std::string(label) + "-" + std::to_string(::getpid()));
    std::filesystem::remove_all(p);
    std::filesystem::create_directories(p);
    return p;
}

ui::session::SessionInfoView openProject(const std::filesystem::path& folder, std::uint64_t revision = 1) {
    ui::session::SessionInfoView v;
    v.project.state = "open";
    v.project.file = (folder / "project.json").string();
    v.project.folder = folder.string();
    v.project.writable = true;
    v.revisions = {revision, 1, revision, false};
    v.apiLevel = 2;
    return v;
}

} // namespace

TEST_CASE("An iteration's status follows its task, and every terminal state reads as finished", "[ui][create]") {
    CHECK(statusOf(ai::TaskState::ExecutingTools, {}) == IterationStatus::Working);
    CHECK(statusOf(ai::TaskState::Preparing, {}) == IterationStatus::Working);
    CHECK(statusOf(ai::TaskState::AwaitingApproval, {}) == IterationStatus::NeedsDecision);
    CHECK(statusOf(ai::TaskState::Completed, {}) == IterationStatus::Done);
    CHECK(statusOf(ai::TaskState::Failed, {}) == IterationStatus::Failed);
    CHECK(statusOf(ai::TaskState::Cancelled, {}) == IterationStatus::Stopped);
    CHECK(statusOf(ai::TaskState::Rejected, {}) == IterationStatus::Declined);

    for (const IterationStatus s : {IterationStatus::Done, IterationStatus::Failed, IterationStatus::Stopped,
                                    IterationStatus::Declined, IterationStatus::NoOutcome}) {
        CHECK(isTerminal(s));
        for (const bool back : {false, true}) {
            // Built as agentsProjection builds it: the store's active() reads the explicit flag
            // (AgentTask::finished), so a terminal iteration must carry it.
            ui::studio::AgentTask t{"x", "#1 x", std::string(agentStateName(s, back)), "Assistant", 0};
            t.finished = isTerminal(s);
            ui::studio::AgentsSlice agents;
            agents.tasks.push_back(t);
            CHECK(agents.active() == nullptr); // the status bar never shows a finished iteration as active
        }
    }
    for (const IterationStatus s : {IterationStatus::Working, IterationStatus::NeedsDecision}) {
        ui::studio::AgentsSlice agents;
        ui::studio::AgentTask t{"x", "#1 x", std::string(agentStateName(s, false)), "Assistant", 0};
        t.finished = isTerminal(s);
        agents.tasks.push_back(t);
        CHECK(agents.active() != nullptr);
    }
    // The journal's names round-trip.
    for (const IterationStatus s :
         {IterationStatus::Done, IterationStatus::Failed, IterationStatus::Stopped, IterationStatus::Declined}) {
        app::JournalOutcome o;
        o.state = std::string(journalStateName(s));
        CHECK(statusFromJournal(o) == s);
    }
    CHECK(statusFromJournal(std::nullopt) == IterationStatus::NoOutcome);
    app::JournalOutcome odd;
    odd.state = "teleported";
    CHECK(statusFromJournal(odd) == IterationStatus::NoOutcome); // never a guess
    CHECK(statusLabel(IterationStatus::Failed, true) == "Failed, rolled back");
}

TEST_CASE("Send, Stop and Undo iteration answer with one reason each", "[ui][create]") {
    ComposerFacts f;
    f.hasPlane = false;
    CHECK(sendGate(f).state == GateState::Hidden);
    f.hasPlane = true;
    CHECK(sendGate(f).reason == "Sign in to a Claude account first");
    f.configured = true;
    CHECK(sendGate(f).reason == "Open a project first");
    f.projectOpen = true;
    f.taskRunning = true;
    f.hasText = true;
    CHECK(sendGate(f).state == GateState::Busy); // a draft is kept, never queued
    CHECK(stopGate(f).enabled());
    f.taskRunning = false;
    CHECK(sendGate(f).enabled());
    CHECK(stopGate(f).state == GateState::Disabled);
    f.hasText = false;
    CHECK(sendGate(f).reason == "Describe a change first");

    CHECK(undoIterationGate(nullptr, 0, false).state == GateState::Disabled);
    Iteration fromJournal;
    fromJournal.id = "s-0/task-1";
    CHECK(undoIterationGate(&fromJournal, 7, true).reason.find("Studio run") != std::string::npos);

    Iteration it;
    it.task = finishedTask("brighter", true, {"scene/brightness"}, /*editState=*/42);
    CHECK(undoIterationGate(&it, 42, true).enabled());                        // its edit is the newest: one Cmd+Z
    CHECK(undoIterationGate(&it, 43, true).reason.find("Later edits") == 0);  // something came after it
    CHECK(undoIterationGate(&it, 42, false).state == GateState::Disabled);    // already undone
    it.task = finishedTask("look around", true, {}, 0);
    CHECK(undoIterationGate(&it, 42, true).reason.find("changed nothing") != std::string::npos);
    it.task = std::make_shared<ai::AgentTask>("running");
    it.task->setState(ai::TaskState::ExecutingTools);
    CHECK(undoIterationGate(&it, 42, true).state == GateState::Busy);
}

TEST_CASE("The log writes an iteration when it sees a task and an outcome copied from it when it ends",
          "[ui][create]") {
    app::JournalState journal;
    app::JournalIteration old;
    old.id = "s-0/task-9";
    old.n = 4;
    old.request = "from yesterday";
    journal.iterations.push_back(old);

    IterationLog log;
    auto foreign = std::make_shared<ai::AgentTask>("another project's");
    log.reset(journal, "s-1", {foreign->id()});
    auto running = std::make_shared<ai::AgentTask>("make it glow");
    running->setState(ai::TaskState::ExecutingTools);

    auto records = log.sync({foreign, running}, "2026-11-27T10:00:00Z");
    REQUIRE(records.size() == 1);
    CHECK(records[0]["type"] == "iteration");
    CHECK(records[0]["id"] == "s-1/" + running->id());
    CHECK(records[0]["n"] == 5); // numbering goes on from the journal
    CHECK(records[0]["request"] == "make it glow");
    CHECK(log.iterations().size() == 2);
    CHECK(log.unfinished().size() == 1);
    CHECK(log.sync({foreign, running}, "later").empty()); // nothing new, nothing finished

    ai::TaskOutcome o;
    o.success = true;
    o.summary = "It glows.";
    o.toolCalls = 3;
    o.iterations = 2;
    o.changedTargets = {"scene/bloom", "scene/emissive"};
    o.usage.inputTokens = 900;
    o.usage.outputTokens = 80;
    running->finish(o);
    records = log.sync({foreign, running}, "2026-11-27T10:00:09Z");
    REQUIRE(records.size() == 1);
    const json& out = records[0];
    CHECK(out["type"] == "outcome");
    CHECK(out["iteration"] == "s-1/" + running->id());
    CHECK(out["state"] == "completed");
    CHECK(out["summary"] == "It glows.");
    CHECK(out["toolCalls"] == 3);
    CHECK(out["modelTurns"] == 2);
    CHECK(out["transaction"]["changedTargets"] == json::array({"scene/bloom", "scene/emissive"}));
    CHECK(out["usage"]["in"] == 900);
    CHECK(log.unfinished().empty());
    CHECK(log.sync({foreign, running}, "again").empty()); // written once

    const auto agents = agentsProjection(log);
    REQUIRE(agents.size() == 1); // this run's iterations only
    CHECK(agents[0].label == "#5 make it glow");
    CHECK(agents[0].state == "done");
    CHECK(log.taskIds().contains(foreign->id()));
    CHECK(log.taskIds().contains(running->id()));
}

TEST_CASE("Steps hide the bookkeeping; the journal note says when nothing is recorded", "[ui][create]") {
    std::vector<ai::Activity> acts(4);
    acts[0].kind = ai::ActivityKind::TaskStarted;
    acts[1].kind = ai::ActivityKind::StateChanged;
    acts[2].kind = ai::ActivityKind::ToolCompleted;
    acts[3].kind = ai::ActivityKind::TaskFinished;
    CHECK(visibleSteps(acts).size() == 2);

    JournalFacts f;
    CHECK(journalNote(f).empty()); // no project: nothing to say
    f.projectOpen = true;
    CHECK(journalNote(f).find("no folder") != std::string::npos);
    f.hasFolder = true;
    CHECK(journalNote(f).find("read-only") != std::string::npos);
    f.writable = true;
    CHECK(journalNote(f).empty());
    f.read.torn = 1;
    CHECK(journalNote(f).find("1 journal line") == 0);
}

TEST_CASE("Create end to end: the journal, the project-switch reset, and the rail rebuilt from the journal",
          "[ui][create][integration]") {
    app::Engine engine{app::EngineMode::Offline};
    REQUIRE(engine.loadComposition(std::filesystem::path(AVGEN_SOURCE_DIR) / "examples" / "helix" / "helix.scene.json")
                .has_value());
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane(engine, &jobs);
    rig.apply(plane);
    rig.script(std::vector<fake::Turn>{
        fake::Turn{"Thickening the fog.",
                         {fake::Call{"c1", "parameter.set", json{{"path", "scene/volumeDensity"}, {"value", 0.2}}}}},
        fake::Turn{"The fog is thicker.", {}},
    });

    ui::studio::StudioStore store;
    CreateModel model("s-test");
    model.plane = &plane;
    model.store = &store;
    const auto now = std::chrono::system_clock::now();

    const auto tide = scratchFolder("tide");
    const auto other = scratchFolder("other");
    store.applyInfo(openProject(tide));
    model.update(now);
    CHECK(model.journalFile() == app::journalPath(tide));
    CHECK(model.log().iterations().empty());
    CHECK(model.resets() == 0); // the first project is adopted, not reset

    REQUIRE(model.composerFacts(true).configured);
    REQUIRE(model.submit("make it foggier", now));
    CHECK_FALSE(model.submit("and again", now)); // one task at a time
    REQUIRE(model.log().iterations().size() == 1);
    const auto task = model.log().iterations().front().task;
    REQUIRE(task != nullptr);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
    while (!task->finished() && std::chrono::steady_clock::now() < deadline) {
        plane.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    plane.pump();
    REQUIRE(task->state() == ai::TaskState::Completed);
    model.update(now);
    CHECK(store.agents.tasks.size() == 1);
    CHECK(store.agents.active() == nullptr);

    // The journal holds exactly the two records, copied from the outcome.
    {
        auto read = app::readJournal(app::journalPath(tide));
        REQUIRE(read);
        REQUIRE(read->iterations.size() == 1);
        const app::JournalIteration& it = read->iterations.front();
        CHECK(it.n == 1);
        CHECK(it.request == "make it foggier");
        CHECK(it.id == "s-test/" + task->id());
        REQUIRE(it.outcome);
        CHECK(it.outcome->state == "completed");
        CHECK(it.outcome->changedTargets == task->outcome().changedTargets);
        CHECK(it.outcome->toolCalls == task->outcome().toolCalls);
        CHECK(it.outcome->summary == task->outcome().summary);
        CHECK(read->report.skipped() == 0);
        // U-20: the Claude Code conversation is recorded, so a reopened project resumes it; the child ran in the
        // project's folder.
        REQUIRE(read->session);
        CHECK(read->session->claudeSession == plane.conversation().claudeSession);
        CHECK(read->session->account == "test");
        const auto starts = rig.records("start");
        REQUIRE(starts.size() == 1);
        CHECK(std::filesystem::path(starts[0].value("cwd", "")) == std::filesystem::weakly_canonical(tide));
    }

    // Another project: the plane's finished history is cleared and the rail is the new project's (empty) journal.
    REQUIRE(plane.history().size() == 1);
    store.applyInfo(openProject(other));
    model.update(now);
    CHECK(model.resets() == 1);
    CHECK(plane.history().empty());
    CHECK(model.log().iterations().empty());
    CHECK(model.journalFile() == app::journalPath(other));
    CHECK(store.agents.tasks.empty());

    // Back to the first: its rail is rebuilt from its journal, and nothing in it is live (undo is the session's).
    store.applyInfo(openProject(tide));
    model.update(now);
    CHECK(model.resets() == 2);
    REQUIRE(model.log().iterations().size() == 1);
    const Iteration& again = model.log().iterations().front();
    CHECK_FALSE(again.live());
    CHECK(again.n == 1);
    CHECK(statusOf(again) == IterationStatus::Done);
    CHECK(undoIterationGate(&again, 1, true).state == GateState::Disabled);
    CHECK_FALSE(std::filesystem::exists(app::journalPath(other))); // a project with no iterations has no journal

    // OQ6: the first project's conversation lost its transcript (another machine, say). Its next request starts a new
    // Claude session briefed from the journal, the journal records the new session, and the task says it was a summary.
    {
        const std::string lost = app::readJournal(app::journalPath(tide))->session->claudeSession;
        REQUIRE(plane.claudeSession() != nullptr);
        plane.claudeSession()->stop();
        if (const auto t = plane.claudeSession()->transcriptFor(lost)) {
            std::filesystem::remove(*t);
        }
        REQUIRE(model.submit("and thicker still", now));
        const auto again = model.log().iterations().back().task;
        REQUIRE(again != nullptr);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{20};
        while (!again->finished() && std::chrono::steady_clock::now() < until) {
            plane.pump();
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        plane.pump();
        REQUIRE(again->state() == ai::TaskState::Completed);
        CHECK(again->contextSummarised());
        model.update(now);
        const auto read = app::readJournal(app::journalPath(tide));
        REQUIRE(read);
        REQUIRE(read->session);
        CHECK(read->session->claudeSession != lost);
        CHECK(read->session->claudeSession == plane.conversation().claudeSession);
        const auto users = rig.userMessages();
        REQUIRE_FALSE(users.empty());
        CHECK(users.back().find("#1 request: make it foggier") != std::string::npos); // the journal's brief
        CHECK(users.back().find("and thicker still") != std::string::npos);
    }

    // A read-only project is never written to.
    auto ro = openProject(other);
    ro.project.writable = false;
    store.applyInfo(ro);
    model.update(now);
    CHECK(journalNote(model.journalFacts()).find("read-only") != std::string::npos);

    std::filesystem::remove_all(tide);
    std::filesystem::remove_all(other);
}
