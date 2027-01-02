// ADR-2278/2279: the Create workspace's decisions, and its model against a real control plane. What is checked:
//   - an iteration's status follows the task's state, and the store's `agents` vocabulary treats every terminal state
//     as finished (so the status bar never shows a done iteration as working);
//   - Send, Stop and Undo iteration answer with one reason each, and Undo iteration is offered exactly while
//     `taskUndoState` says the iteration's edit is the newest;
//   - the log writes one `iteration` record and the person's `message` records per task when it first sees it, and one
//     `outcome` record and the orchestrator's `message` when it ends, copied from the task's outcome, numbering on from
//     the journal it was given;
//   - Send while an iteration runs keeps the message for the next turn, and the waiting messages go on their own when
//     that iteration ends (C0.3);
//   - end to end, with the fake `claude` and the real engine: the journal is written into the project folder, a
//     project switch clears the plane's finished history and rebuilds the rail from the new project's journal, and
//     coming back rebuilds the first project's rail from its journal, with nothing live left in it.

#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_claude.hpp"
#include "ui/workspace/create_thread_logic.hpp"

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
    CHECK(sendGate(f).enabled()); // C0.3: while a turn runs, Send keeps the message for the next one
    CHECK(sendAction(f) == SendAction::Queue);
    CHECK(stopGate(f).enabled());
    f.hasText = false;
    CHECK(sendGate(f).reason == "Describe a change first");
    f.waiting = 2;
    CHECK_FALSE(sendGate(f).enabled()); // nothing new to add while it runs
    f.taskRunning = false;
    CHECK(sendGate(f).enabled()); // the waiting messages can go now, with no draft
    CHECK(sendAction(f) == SendAction::Start);
    f.waiting = 0;
    f.hasText = true;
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
    REQUIRE(records.size() == 2);
    CHECK(records[0]["type"] == "iteration");
    CHECK(records[0]["id"] == "s-1/" + running->id());
    CHECK(records[0]["n"] == 5); // numbering goes on from the journal
    CHECK(records[0]["request"] == "make it glow");
    // A task started elsewhere (no messages given): its prompt is the person's message, verbatim.
    CHECK(records[1]["type"] == "message");
    CHECK(records[1]["role"] == "person");
    CHECK(records[1]["text"] == "make it glow");
    CHECK(records[1]["iteration"] == "s-1/" + running->id());
    CHECK(records[1]["id"] == "s-1/" + running->id() + "/p1");
    CHECK(log.iterations().size() == 2);
    CHECK(log.unfinished().size() == 1);
    CHECK(log.sync({foreign, running}, "later").empty()); // nothing new, nothing finished

    // C1: the projection carries what the one-writer guard and the status bar decide with.
    {
        ai::Activity started;
        started.kind = ai::ActivityKind::ToolStarted;
        started.title = "scene.set_parameter";
        running->append(started);
        const auto live = agentsProjection(log);
        REQUIRE(live.size() == 1);
        CHECK(live[0].phase == ui::studio::AgentTask::Phase::Working);
        CHECK(live[0].holdsWriter()); // a running task holds the writer
        CHECK(live[0].step == "scene.set_parameter");
        CHECK(currentStep(*running) == "scene.set_parameter");
    }

    ai::TaskOutcome o;
    o.success = true;
    o.summary = "It glows.";
    o.toolCalls = 3;
    o.iterations = 2;
    o.changedTargets = {"scene/bloom", "scene/emissive"};
    o.affected = json{{"nodes", {{"added", {"Glow"}}}}, {"jobs", {"s-1/job-2"}}};
    o.usage.inputTokens = 900;
    o.usage.outputTokens = 80;
    running->finish(o);
    records = log.sync({foreign, running}, "2026-11-27T10:00:09Z");
    REQUIRE(records.size() == 2);
    const json& out = records[0];
    CHECK(records[1]["type"] == "message");
    CHECK(records[1]["role"] == "orchestrator");
    CHECK(records[1]["text"] == "It glows."); // what the session returned, verbatim
    CHECK(records[1]["id"] == "s-1/" + running->id() + "/o");
    CHECK(log.messages().size() == 2);
    CHECK(out["type"] == "outcome");
    CHECK(out["iteration"] == "s-1/" + running->id());
    CHECK(out["state"] == "completed");
    CHECK(out["summary"] == "It glows.");
    CHECK(out["toolCalls"] == 3);
    CHECK(out["modelTurns"] == 2);
    CHECK(out["transaction"]["changedTargets"] == json::array({"scene/bloom", "scene/emissive"}));
    CHECK(out["transaction"]["affected"] == o.affected); // U-8: the whole block, job ids included
    CHECK(out["usage"]["in"] == 900);
    CHECK(log.unfinished().empty());
    CHECK(log.sync({foreign, running}, "again").empty()); // written once

    const auto agents = agentsProjection(log);
    REQUIRE(agents.size() == 1); // this run's iterations only
    CHECK(agents[0].label == "#5 make it glow");
    CHECK(agents[0].state == "done");
    CHECK(log.taskIds().contains(foreign->id()));
    CHECK(log.taskIds().contains(running->id()));

    // The person's own messages, when the task was submitted with them: one record each, in order.
    auto next = std::make_shared<ai::AgentTask>("first\n\nsecond");
    next->setState(ai::TaskState::ExecutingTools);
    log.expectMessages(next->id(), {"first", "second"});
    records = log.sync({foreign, running, next}, "2026-11-27T10:01:00Z");
    REQUIRE(records.size() == 3);
    CHECK(records[1]["text"] == "first");
    CHECK(records[2]["text"] == "second");
    CHECK(records[2]["id"] == "s-1/" + next->id() + "/p2");

    // A failure's reason is the outcome's error (a system card), not an orchestrator message.
    ai::TaskOutcome failed;
    failed.summary = "the provider failed";
    failed.error = "the provider failed";
    next->finish(failed);
    records = log.sync({foreign, running, next}, "2026-11-27T10:01:05Z");
    REQUIRE(records.size() == 1);
    CHECK(records[0]["type"] == "outcome");
}

TEST_CASE("Waiting messages go on their own only when the iteration they waited for ends Done or Failed",
          "[ui][create]") {
    ComposerFacts f;
    f.configured = true;
    f.projectOpen = true;
    CHECK_FALSE(flushWaiting(f, IterationStatus::Done)); // nothing waits
    f.waiting = 2;
    CHECK(flushWaiting(f, IterationStatus::Done));
    CHECK(flushWaiting(f, IterationStatus::Failed));
    CHECK_FALSE(flushWaiting(f, IterationStatus::Stopped));  // the person stopped it: they send when they want
    CHECK_FALSE(flushWaiting(f, IterationStatus::Declined));
    CHECK_FALSE(flushWaiting(f, IterationStatus::Paused));
    CHECK_FALSE(flushWaiting(f, std::nullopt));
    f.taskRunning = true;
    CHECK_FALSE(flushWaiting(f, IterationStatus::Done));
    f.taskRunning = false;
    f.showActive = true;
    CHECK_FALSE(flushWaiting(f, IterationStatus::Done)); // nothing starts on its own during a show
    f.showActive = false;
    f.configured = false;
    CHECK_FALSE(flushWaiting(f, IterationStatus::Done));

    CHECK(joinMessages({"one", "", "two"}) == "one\n\ntwo");
    CHECK(personMessageId("s-1/task-2", 3) == "s-1/task-2/p3");
    CHECK(orchestratorMessageId("s-1/task-2") == "s-1/task-2/o");
    CHECK_FALSE(isTerminal(IterationStatus::Paused));
    CHECK(statusLabel(IterationStatus::Paused, false) == "Paused");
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
    REQUIRE(engine.loadComposition(std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json")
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
    CHECK(model.log().messages().size() == 2); // the person's request and the orchestrator's answer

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
        // C0.3: the thread's messages, verbatim.
        REQUIRE(read->messages.size() == 2);
        CHECK(read->messages[0].role == "person");
        CHECK(read->messages[0].text == "make it foggier");
        CHECK(read->messages[1].role == "orchestrator");
        CHECK(read->messages[1].text == task->outcome().summary);
        CHECK(read->messages[1].iteration == it.id);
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
    CHECK(model.log().messages().size() == 2); // the thread comes back with the journal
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

TEST_CASE("Create end to end: messages typed while an iteration runs go as the orchestrator's next turn",
          "[ui][create][integration]") {
    app::Engine engine{app::EngineMode::Offline};
    REQUIRE(engine.loadComposition(std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json")
                .has_value());
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane(engine, &jobs);
    rig.apply(plane);
    rig.script(std::vector<fake::Turn>{
        fake::Turn{"Looking first.",
                   {fake::Call{"c1", "parameter.set", json{{"path", "scene/volumeDensity"}, {"value", 0.2}}}},
                   {},
                   json{{"delayMs", 200}}},
        fake::Turn{"Done with the fog.", {}},
        fake::Turn{"And the rest, as you asked.", {}},
    });
    ui::studio::StudioStore store;
    CreateModel model("s-wait");
    model.plane = &plane;
    model.store = &store;
    const auto now = std::chrono::system_clock::now();
    const auto folder = scratchFolder("wait");
    store.applyInfo(openProject(folder));
    model.update(now);

    const auto finish = [&](const std::shared_ptr<ai::AgentTask>& t) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
        while (!t->finished() && std::chrono::steady_clock::now() < deadline) {
            plane.pump();
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        plane.pump();
        REQUIRE(t->finished());
    };

    REQUIRE(model.submit("make it foggier", now));
    const auto first = model.log().iterations().front().task;
    // Typed while it runs: Send keeps them.
    REQUIRE(sendAction(model.composerFacts(true)) == SendAction::Queue);
    model.queue("then brighter");
    model.queue("and slower");
    CHECK(model.composerFacts(false).waiting == 2);
    finish(first);
    model.update(now); // the outcome is written; the waiting messages are the next turn
    CHECK(model.waiting().empty());
    REQUIRE(model.log().iterations().size() == 2);
    const Iteration& second = model.log().iterations().back();
    CHECK(second.request == "then brighter\n\nand slower");
    finish(second.task);
    model.update(now);

    auto read = app::readJournal(app::journalPath(folder));
    REQUIRE(read);
    REQUIRE(read->iterations.size() == 2);
    std::vector<std::string> person;
    for (const app::JournalMessage& m : read->messages) {
        if (m.role == "person") {
            person.push_back(m.text);
        }
    }
    CHECK(person == std::vector<std::string>{"make it foggier", "then brighter", "and slower"});
    std::filesystem::remove_all(folder);
}

TEST_CASE("Create through the bound seam: a usage limit and a sign-in pause the iteration; stop keeps or undoes it",
          "[ui][create][integration][c03]") {
    REQUIRE(claude::bound());
    app::Engine engine{app::EngineMode::Offline};
    REQUIRE(engine.loadComposition(std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json")
                .has_value());
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane(engine, &jobs);
    rig.apply(plane, "acc-studio");
    rig.script(std::vector<fake::Turn>{
        fake::Turn{"Thickening the fog.",
                   {fake::Call{"c1", "parameter.set", json{{"path", "scene/volumeDensity"}, {"value", 0.2}}}},
                   {},
                   json{{"rateLimit", json{{"status", "allowed_warning"}, {"rateLimitType", "seven_day"},
                                           {"utilization", 0.97}, {"resetsAt", 1796544000}}}}},
        fake::Turn{{}, {}, {}, json{{"limit", json{{"resetsAt", 1796544000}, {"rateLimitType", "seven_day"}}}}},
        fake::Turn{{}, {}, {}, json{{"authFailure", true}}},
    });
    ui::studio::StudioStore store;
    CreateModel model("s-pause");
    model.plane = &plane;
    model.store = &store;
    const auto now = std::chrono::system_clock::now();
    const auto folder = scratchFolder("pause");
    store.applyInfo(openProject(folder));
    model.update(now);
    const auto settle = [&](const std::shared_ptr<ai::AgentTask>& t) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
        while (!t->finished() && t->state() != ai::TaskState::Paused && std::chrono::steady_clock::now() < deadline) {
            plane.pump();
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        plane.pump();
    };

    // 1. A usage limit mid-iteration: Paused, its reason copied through the seam, the usage in memory.
    REQUIRE(model.submit("make it foggier", now));
    const auto task = model.log().newest()->task;
    settle(task);
    REQUIRE(task->state() == ai::TaskState::Paused);
    model.update(now);
    CHECK(statusOf(*model.log().newest()) == IterationStatus::Paused);
    CHECK(model.composerFacts(true).taskRunning); // a paused iteration holds the plane: Send queues
    const auto pause = claude::pauseOf(*task);
    REQUIRE(pause);
    CHECK(pause->reason == claude::Pause::Reason::UsageLimit);
    CHECK(pause->account == "acc-studio");
    CHECK(pause->rateLimitType == "seven_day");
    const auto usage = claude::usage(&plane, {}, "acc-studio");
    REQUIRE(usage);
    CHECK(usage->status == "rejected");
    CHECK(claude::activeAccount(plane) == "acc-studio");
    HeaderFacts hf;
    hf.configured = true;
    hf.projectOpen = true;
    hf.newest = model.log().newest();
    hf.pause = pause;
    CHECK(headerFor(hf).chip == "Paused: usage limit");
    const LimitBanner b = limitBannerFor(pause, {{"acc-studio", "Studio", true, true}, {"acc-home", "Personal", true, false}},
                                         false, {});
    REQUIRE(b.switchTo.size() == 1);
    CHECK(b.title.find("Studio reached its weekly limit") == 0);

    // 2. Stop and keep: the iteration ends and nothing more is paused.
    REQUIRE(claude::stop(plane, true));
    settle(task);
    CHECK(task->finished());
    model.update(now);
    CHECK_FALSE(claude::pauseOf(*task));

    // 3. Not signed in: Paused for a sign-in.
    REQUIRE(model.submit("then brighter", now));
    const auto second = model.log().newest()->task;
    settle(second);
    REQUIRE(second->state() == ai::TaskState::Paused);
    const auto signIn = claude::pauseOf(*second);
    REQUIRE(signIn);
    CHECK(signIn->reason == claude::Pause::Reason::SignIn);
    hf.newest = model.log().newest();
    hf.pause = signIn;
    CHECK(headerFor(hf).chip == "Sign-in needed");
    REQUIRE(claude::stop(plane, false)); // stop and undo
    settle(second);
    CHECK(second->finished());
    CHECK_FALSE(claude::resume(plane)); // nothing is paused now
    std::filesystem::remove_all(folder);
}

TEST_CASE("Stop is offered in every state an iteration is not finished, including while its tools apply changes",
          "[ui][create]") {
    using ai::TaskState;
    for (TaskState state : {TaskState::Preparing, TaskState::WaitingForModel, TaskState::ExecutingTools,
                            TaskState::Validating, TaskState::RollingBack, TaskState::AwaitingApproval,
                            TaskState::Committing, TaskState::Paused}) {
        auto task = std::make_shared<ai::AgentTask>("make it warmer");
        task->setState(state);
        REQUIRE_FALSE(task->finished());
        ComposerFacts f;
        f.hasPlane = true;
        f.configured = true;
        f.projectOpen = true;
        f.taskRunning = !task->finished(); // exactly what CreateModel::composerFacts derives
        CHECK(stopGate(f).enabled());
    }
    for (TaskState state : {TaskState::Completed, TaskState::Failed, TaskState::Cancelled, TaskState::Rejected}) {
        auto task = std::make_shared<ai::AgentTask>("done");
        task->setState(state);
        ComposerFacts f;
        f.hasPlane = true;
        f.taskRunning = !task->finished();
        CHECK_FALSE(stopGate(f).enabled());
    }
}

// Attached files: a safe name, never over an existing file, a copy not a link, and the line the orchestrator reads.
TEST_CASE("attachment names are safe and readable", "[create][attach]") {
    using avgen::ui::workspace::attachmentFileName;
    CHECK(attachmentFileName("mood board.png") == "mood board.png");
    CHECK(attachmentFileName("../../etc/passwd") == "_.._etc_passwd");
    CHECK(attachmentFileName("a/b\\c:d.txt") == "a_b_c_d.txt");
    CHECK(attachmentFileName("..") == "attachment");
    CHECK(attachmentFileName("") == "attachment");
    CHECK(attachmentFileName(".hidden") == "hidden");
    CHECK(attachmentFileName("name.") == "name");
}

TEST_CASE("a copied reference never overwrites and is a real copy", "[create][attach]") {
    namespace fs = std::filesystem;
    using namespace avgen::ui::workspace;
    const fs::path root = fs::temp_directory_path() / ("avgen-attach-" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "outside");
    fs::create_directories(root / "project");
    {
        std::ofstream(root / "outside" / "ref.png", std::ios::binary) << "bytes";
    }
    std::string error;
    const fs::path first = copyReference(root / "outside" / "ref.png", root / "project", error);
    const fs::path second = copyReference(root / "outside" / "ref.png", root / "project", error);
    const fs::path third = copyReference(root / "outside" / "ref.png", root / "project", error);
    CHECK(first == root / "project" / "references" / "ref.png");
    CHECK(second == root / "project" / "references" / "ref-2.png");
    CHECK(third == root / "project" / "references" / "ref-3.png");
    CHECK_FALSE(fs::is_symlink(first));
    CHECK(fs::file_size(first) == 5);
    // A missing source says so and makes nothing.
    CHECK(copyReference(root / "outside" / "gone.png", root / "project", error).empty());
    CHECK_FALSE(error.empty());
    fs::remove_all(root);
}

TEST_CASE("the orchestrator is told the attached paths", "[create][attach]") {
    using avgen::ui::workspace::withAttachments;
    CHECK(withAttachments("make it dusk", {}) == "make it dusk");
    CHECK(withAttachments("make it dusk", {"references/a.png", "assets/models/b.glb"}) ==
          "make it dusk\n\nAttached: references/a.png, assets/models/b.glb");
    CHECK(withAttachments("", {"references/a.png"}) == "Attached: references/a.png");
}
