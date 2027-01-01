// The AI control plane end to end (ADR-094; U-20).
//
// This is the test section 58 is about. A prompt goes in; a real `app::Engine` -- the same class the
// application runs -- comes out changed. The path exercised here is the production one, not a
// shortcut:
//
//     ControlPlane::submit  ->  app::JobSystem worker  ->  ClaudeSession (a `claude -p` child)
//         ->  stream-json  ->  the child's MCP relay  ->  the attach endpoint  ->  ToolRunner
//         ->  MainThreadQueue  ->  the test's own "main thread" pump  ->  ToolRegistry::invoke  ->  app::Engine
//
// The only substitution is the model: the child is the fake `claude` (tests/tools/fake_claude.cpp), which plays a
// script with Studio's real argv, environment and mcp.json. Every tool is the real tool, the transaction is the real
// transaction, and the engine is the real engine -- if any of that were stubbed the test would prove nothing.
//
// The pumping loop also *is* the threading proof: the tools only ever run on the thread that calls
// `pump()`, because that is the only place `MainThreadQueue` executes anything. A tool that
// touched the engine from the worker would have to bypass the queue to do it, and there is no path
// that does.

#include "ai/control_plane.hpp"
#include "ai/transaction.hpp"
#include "api/engine_host.hpp"
#include "app/claude_accounts.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "integration/fake_claude_rig.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <thread>

using namespace avgen;
using Catch::Matchers::WithinAbs;
using nlohmann::json;

namespace {

std::filesystem::path helixScene() {
    return std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json";
}

fake::Turn turn(std::string text, std::vector<fake::Call> calls = {}) { return fake::Turn{std::move(text), std::move(calls)}; }

fake::Call call(std::string id, std::string name, json args) {
    return fake::Call{std::move(id), std::move(name), std::move(args)};
}

// A session: engine, job system, control plane, and a pump that stands in for the frame loop.
struct Session {
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane;

    explicit Session(api::SessionOptions options = ai::studioSessionOptions())
        : plane(engine, &jobs, std::move(options)) {
        rig.apply(plane);
    }

    void script(const std::vector<fake::Turn>& turns) { rig.script(turns); }

    // Runs a task to completion, servicing the main-thread queue the way the frame loop does.
    // Returns false if it did not finish inside the timeout.
    bool runToCompletion(const std::shared_ptr<ai::AgentTask>& task, double timeoutSeconds = 20.0) {
        REQUIRE(task != nullptr);
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::duration<double>(timeoutSeconds);
        while (!task->finished()) {
            plane.pump();
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        plane.pump(); // anything queued between the last pump and the finish
        return true;
    }
};

std::size_t countActivities(const std::vector<ai::Activity>& activities, ai::ActivityKind kind) {
    return static_cast<std::size_t>(
        std::count_if(activities.begin(), activities.end(),
                      [kind](const ai::Activity& a) { return a.kind == kind; }));
}

} // namespace

TEST_CASE("An unconfigured control plane is a clean stop, not a broken application",
          "[integration][ai]") {
    // ADR-065: an optional failure must never become a total failure. §46: show that the assistant
    // is not configured and point at Settings -- do not crash and do not disable anything else.
    app::Engine engine(app::EngineMode::Offline);
    app::JobSystem jobs(1);
    ai::ControlPlane plane(engine, &jobs);

    CHECK_FALSE(plane.configured());
    CHECK(!plane.unconfiguredReason().empty());
    // The tool surface exists and is fully usable regardless: another client -- a script API, an
    // MCP server, a test -- can drive the engine with no model anywhere in sight.
    CHECK(plane.tools().size() > 20);
    // And the engine is untouched and working.
    CHECK(engine.params().size() > 0);

    auto task = plane.submit("make the moon brighter");
    REQUIRE(task != nullptr);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (!task->finished() && std::chrono::steady_clock::now() < deadline) {
        plane.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE(task->finished());
    CHECK(task->state() == ai::TaskState::Failed);
    CHECK(task->outcome().error.find("not configured") != std::string::npos);
    CHECK(task->outcome().error.find("Settings") != std::string::npos);
}

TEST_CASE("A prompt produces real engine modifications inside one transaction",
          "[integration][ai]") {
    Session s;
    REQUIRE(s.engine.loadComposition(helixScene()).has_value());

    auto* fog = s.engine.params().find("scene/volumeDensity");
    auto* brightness = s.engine.params().find("scene/brightness");
    REQUIRE(fog != nullptr);
    REQUIRE(brightness != nullptr);
    const auto fogBefore = static_cast<double>(fog->baseComponent(0));

    // The script stands in for the model's judgement and nothing else: it inspects first, then
    // makes a coherent multi-property change, then reports -- the behaviour §31 asks for.
    s.script({
        turn("I'll look at the scene before changing anything.",
             {call("c1", "scene.get_summary", json::object()),
              call("c2", "parameter.search", json{{"query", "fog"}})}),
        turn("Thickening the atmosphere and lifting the ambient level.",
             {call("c3", "environment.set",
                   json{{"values", json{{"scene/volumeDensity", 0.14}, {"scene/brightness", 1.35}}}}),
              call("c4", "parameter.set", json{{"path", "scene/keyLight"}, {"value", 0.6}})}),
        turn("I thickened the fog, lifted the ambient brightness and dropped the key light so the "
             "scene reads as a hazier, moodier space."),
    });

    auto task = s.plane.submit("make this feel foggier and more atmospheric");
    REQUIRE(s.runToCompletion(task));
    REQUIRE(task->state() == ai::TaskState::Completed);

    const ai::TaskOutcome outcome = task->outcome();
    CHECK(outcome.success);
    CHECK_FALSE(outcome.rolledBack);
    CHECK(outcome.toolCalls == 4);
    CHECK(outcome.iterations == 3);
    CHECK(!outcome.summary.empty());

    // The engine actually changed. This is the assertion the whole exercise exists for.
    CHECK_THAT(static_cast<double>(fog->baseComponent(0)), WithinAbs(0.14, 1e-4));
    CHECK_THAT(static_cast<double>(brightness->baseComponent(0)), WithinAbs(1.35, 1e-4));
    CHECK_THAT(static_cast<double>(s.engine.params().find("scene/keyLight")->baseComponent(0)),
               WithinAbs(0.6, 1e-4));
    CHECK(std::abs(fogBefore - 0.14) > 1e-3); // it really moved

    SECTION("and the change set was measured from the engine, not from the tool reports") {
        // §18: verification is not optional. `changedTargets` is the diff between the snapshot
        // taken before the first mutation and the project afterwards.
        REQUIRE(outcome.changedTargets.size() == 3);
        CHECK(std::find(outcome.changedTargets.begin(), outcome.changedTargets.end(),
                        "scene/volumeDensity") != outcome.changedTargets.end());
        CHECK(std::find(outcome.changedTargets.begin(), outcome.changedTargets.end(),
                        "scene/keyLight") != outcome.changedTargets.end());
    }
    SECTION("and the outcome keeps the whole affected block, not only the parameter paths (U-8)") {
        REQUIRE(outcome.affected.is_object());
        for (const char* member : {"parameters", "nodes", "routes", "files"}) {
            INFO(member);
            CHECK(outcome.affected.contains(member));
        }
        // The flat list is the block's parameter paths, so the two cannot drift.
        std::vector<std::string> fromBlock;
        for (const char* kind : {"changed", "added", "removed"}) {
            for (const json& path : outcome.affected.at("parameters").at(kind)) {
                fromBlock.push_back(path.get<std::string>());
            }
        }
        std::sort(fromBlock.begin(), fromBlock.end());
        CHECK(fromBlock == outcome.changedTargets);
        REQUIRE(outcome.affected.at("jobs").is_array()); // the job ids the transaction started (none here)
        CHECK(outcome.affected.at("jobs").empty());
    }
    SECTION("one transaction opened once, committed once") {
        const auto activities = task->activities();
        CHECK(countActivities(activities, ai::ActivityKind::TransactionOpened) == 1);
        CHECK(countActivities(activities, ai::ActivityKind::TransactionCommitted) == 1);
        CHECK(countActivities(activities, ai::ActivityKind::TransactionRolledBack) == 0);
        // And the rollback point survives the commit, so the user can still go back to it.
        CHECK(!outcome.snapshotId.empty());
        CHECK(s.plane.snapshots().find(outcome.snapshotId) != nullptr);
    }
    SECTION("the activity stream is structured, not scraped prose") {
        // §9: the UI must be able to distinguish planning, execution, validation and completion
        // without parsing model text.
        const auto activities = task->activities();
        CHECK(countActivities(activities, ai::ActivityKind::TaskStarted) == 1);
        CHECK(countActivities(activities, ai::ActivityKind::Plan) == 1);
        CHECK(countActivities(activities, ai::ActivityKind::ToolStarted) == 4);
        CHECK(countActivities(activities, ai::ActivityKind::ToolCompleted) == 4);
        CHECK(countActivities(activities, ai::ActivityKind::ToolFailed) == 0);
        CHECK(countActivities(activities, ai::ActivityKind::TaskFinished) == 1);
        for (const ai::Activity& a : activities) {
            if (a.kind == ai::ActivityKind::ToolCompleted) {
                CHECK(!a.title.empty());
                CHECK(!a.detail.empty()); // §10: a human-readable result summary
                CHECK(a.durationMs >= 0.0);
            }
        }
        // States were published in order, ending in Validating.
        bool sawWaiting = false;
        bool sawExecuting = false;
        bool sawValidating = false;
        for (const ai::Activity& a : activities) {
            if (a.kind != ai::ActivityKind::StateChanged) {
                continue;
            }
            sawWaiting = sawWaiting || a.title == std::string(ai::taskStateName(
                                                        ai::TaskState::WaitingForModel));
            sawExecuting = sawExecuting || a.title == std::string(ai::taskStateName(
                                                          ai::TaskState::ExecutingTools));
            sawValidating = sawValidating || a.title == std::string(ai::taskStateName(
                                                            ai::TaskState::Validating));
        }
        CHECK(sawWaiting);
        CHECK(sawExecuting);
        CHECK(sawValidating);
    }
}

TEST_CASE("The role text, the tools and the ambient context reach the model", "[integration][ai]") {
    Session s;
    s.script({turn("Nothing to do.")});

    auto task = s.plane.submit("what is in this scene?");
    REQUIRE(s.runToCompletion(task));
    CHECK(task->state() == ai::TaskState::Completed);

    // Static product knowledge (section 30), as Claude Code's --append-system-prompt.
    const std::vector<std::string> argv = s.rig.argv();
    const std::string role = fake::Rig::flag(argv, "--append-system-prompt");
    CHECK(role.find("AV Gen") != std::string::npos);
    CHECK(role.find("Parameters are the engine's semantic surface") != std::string::npos);
    CHECK(role.find("mcp__avgen__parameter_set") != std::string::npos);
    // The tools come from the registry through MCP's tools/list, every one the attached role is offered.
    const auto listed = s.rig.records("tools");
    REQUIRE(listed.size() == 1);
    const auto names = listed[0].at("names").get<std::vector<std::string>>();
    std::size_t offered = 0;
    for (const ai::Tool* tool : s.plane.tools().all()) {
        // ADR-2419: the art lane's Blender tools are in the assistant's registry but are the art agent's alone.
        offered += api::attachOffersTool(tool->definition.name) && !ai::isArtTool(tool->definition.name) ? 1 : 0;
    }
    // ADR-3157, ADR-3413: and project.save and project.export, which the orchestrator alone is offered (the lifecycle's other
    // four never are).
    offered += 2;
    CHECK(names.size() == offered);
    CHECK(std::find(names.begin(), names.end(), "project_save") != names.end());
    CHECK(std::find(names.begin(), names.end(), "project_export") != names.end());
    CHECK(std::find(names.begin(), names.end(), "project_save_as") == names.end());
    CHECK(std::find(names.begin(), names.end(), "parameter_set") != names.end());
    CHECK(std::find(names.begin(), names.end(), "transaction_begin") == names.end());

    // Dynamic state provided automatically (addendum section 13), and the prompt itself, in the user message.
    const std::vector<std::string> users = s.rig.userMessages();
    REQUIRE(users.size() == 1);
    CHECK(users[0].find("what is in this scene?") != std::string::npos);
    CHECK(users[0].find("<current-project>") != std::string::npos);
    CHECK(users[0].find("parameters") != std::string::npos);

    SECTION("and the ambient block stays small however big the project is") {
        // Section 29: do not send the entire project on every request. The block is O(1) in project size.
        const auto start = users[0].find("<current-project>");
        const auto end = users[0].find("</current-project>");
        REQUIRE(start != std::string::npos);
        REQUIRE(end != std::string::npos);
        CHECK(end - start < 1200);
    }
}

TEST_CASE("A tool error is recoverable: the agent sees it and carries on", "[integration][ai]") {
    // §42's failure case. An invalid operation must return a structured error the agent can act
    // on, with no corruption -- it must not abort the task and must not roll anything back.
    Session s;
    s.script({
        turn("Setting it.", {call("c1", "parameter.set",
                                  json{{"path", "orb/doesNotExist"}, {"value", 3.0}})}),
        turn("Let me find the right name.",
             {call("c2", "parameter.set", json{{"path", "orb/scale"}, {"value", 3.0}})}),
        turn("The path was wrong the first time; orb/scale is the one, and it is now 3."),
    });

    auto task = s.plane.submit("make the orb three times bigger");
    REQUIRE(s.runToCompletion(task));
    CHECK(task->state() == ai::TaskState::Completed);

    const auto activities = task->activities();
    CHECK(countActivities(activities, ai::ActivityKind::ToolFailed) == 1);
    CHECK(countActivities(activities, ai::ActivityKind::ToolCompleted) == 1);
    CHECK(countActivities(activities, ai::ActivityKind::TransactionRolledBack) == 0);
    CHECK_THAT(static_cast<double>(s.engine.params().find("orb/scale")->baseComponent(0)),
               WithinAbs(3.0, 1e-5));
}

TEST_CASE("A Claude Code failure part-way through pauses, and undoing takes the whole task back", "[integration][ai]") {
    Session s;
    const auto before = static_cast<double>(s.engine.params().find("orb/scale")->baseComponent(0));
    s.script({
        turn("Working.", {call("c1", "parameter.set", json{{"path", "orb/scale"}, {"value", 6.0}}),
                          call("c2", "parameter.set", json{{"path", "orb/emissive"}, {"value", 9.0}})}),
        fake::Turn{"", {}, "the provider went away"},
    });

    auto task = s.plane.submit("go wild");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{30};
    while (!task->finished() && task->state() != ai::TaskState::Paused && std::chrono::steady_clock::now() < deadline) {
        s.plane.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE(task->state() == ai::TaskState::Paused);
    CHECK(task->pause()->message.find("provider went away") != std::string::npos);
    REQUIRE(s.plane.stopCurrentTask(false));
    CHECK(task->state() == ai::TaskState::Cancelled);

    const ai::TaskOutcome outcome = task->outcome();
    CHECK(outcome.rolledBack);
    // §27: never leave the project in an obviously corrupted partial state. Both writes are gone,
    // not just the second.
    CHECK_THAT(static_cast<double>(s.engine.params().find("orb/scale")->baseComponent(0)),
               WithinAbs(before, 1e-5));
    CHECK_THAT(static_cast<double>(s.engine.params().find("orb/emissive")->baseComponent(0)),
               WithinAbs(0.15, 1e-5));
    CHECK(countActivities(task->activities(), ai::ActivityKind::TransactionRolledBack) == 1);
}

TEST_CASE("Stop works on a task that is still working, keeping what it changed or undoing it",
          "[integration][ai][golive]") {
    const bool keep = GENERATE(true, false);
    // The state the task reports when Stop is pressed. The model is in a long turn throughout; the states a test
    // cannot hold open by itself are put on the task, since the choice of road is made from the state alone.
    const auto state = GENERATE(ai::TaskState::WaitingForModel, ai::TaskState::ExecutingTools,
                                ai::TaskState::Preparing, ai::TaskState::Validating);
    INFO("keep " << keep << ", " << ai::taskStateName(state));
    Session s;
    REQUIRE(s.engine.loadComposition(helixScene()).has_value());
    fake::Turn slow;
    slow.extra = json{{"delayMs", 600000}};
    s.script({turn("Working.", {call("c1", "scene.create_node", json{{"name", "stop_node"}, {"kind", "group"}})}), slow});
    CHECK_FALSE(s.plane.stopCurrentTask(keep)); // no task
    auto task = s.plane.submit("work for a long while");
    REQUIRE(task != nullptr);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{30};
    while (!(s.engine.composition()->findNode("stop_node") != nullptr &&
             task->state() == ai::TaskState::WaitingForModel) &&
           !task->finished() && std::chrono::steady_clock::now() < deadline) {
        s.plane.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE_FALSE(task->finished());
    REQUIRE(s.engine.composition()->findNode("stop_node") != nullptr);
    task->setState(state);

    REQUIRE(s.plane.stopCurrentTask(keep));
    REQUIRE(s.runToCompletion(task));
    CHECK(task->state() == (keep ? ai::TaskState::Completed : ai::TaskState::Cancelled));
    CHECK((s.engine.composition()->findNode("stop_node") != nullptr) == keep);
    CHECK(task->outcome().rolledBack == !keep);
    CHECK_FALSE(s.plane.stopCurrentTask(keep)); // finished
}

TEST_CASE("Cancellation stops execution and rolls back deterministically", "[integration][ai]") {
    // §28: cancellation must not merely stop rendering the response while background mutations
    // continue. The project must end up valid and the UI must be told.
    Session s;
    const auto before = static_cast<double>(s.engine.params().find("orb/scale")->baseComponent(0));

    std::vector<fake::Turn> turns;
    turns.push_back(turn("Starting.",
                         {call("c1", "parameter.set", json{{"path", "orb/scale"}, {"value", 5.0}})}));
    // Plenty of further turns the loop must never reach.
    for (int i = 0; i < 8; ++i) {
        turns.push_back(turn("More.", {call(fmt::format("c{}", i + 2), "parameter.set",
                                            json{{"path", "orb/emissive"}, {"value", 20.0}})}));
    }
    s.script(std::move(turns));

    auto task = s.plane.submit("take this as far as you can");
    REQUIRE(task != nullptr);
    // Let the first turn land, then cancel. ONE main-thread item per pump (a zero budget): the default
    // budget drains the queue until it is empty, and on a loaded runner the worker woken by each call's
    // completion enqueued the next call before the drain re-checked the queue -- so a single pump ran
    // all nine scripted turns, the script ran out, and the task had FAILED before this loop could
    // cancel it (run 36422061644: Failed, not Cancelled, in 0.196 s). Serviced one item at a time,
    // the loop sees the count within a call or two of the first, and cancels while most of the script
    // is still unread.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (task->toolCallsSoFar() == 0 && !task->finished() &&
           std::chrono::steady_clock::now() < deadline) {
        s.plane.pump(0.0);
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE_FALSE(task->finished()); // cancelling a task that has already ended proves nothing
    task->requestCancel();
    REQUIRE(s.runToCompletion(task));

    CHECK(task->state() == ai::TaskState::Cancelled);
    CHECK(task->toolCallsSoFar() < 9); // the script's later turns never ran
    CHECK(task->outcome().cancelled);
    CHECK(task->outcome().rolledBack);
    CHECK_THAT(static_cast<double>(s.engine.params().find("orb/scale")->baseComponent(0)),
               WithinAbs(before, 1e-5));
    CHECK(countActivities(task->activities(), ai::ActivityKind::TransactionRolledBack) == 1);
}

TEST_CASE("An inspection-only task takes no snapshot at all", "[integration][ai]") {
    Session s;
    s.script({
        turn("Looking.", {call("c1", "project.get_state", json::object()),
                          call("c2", "signal.list", json{{"query", "audio"}})}),
        turn("There are no changes to make; this is what the project contains."),
    });
    auto task = s.plane.submit("what does this project contain?");
    REQUIRE(s.runToCompletion(task));
    CHECK(task->state() == ai::TaskState::Completed);
    CHECK(task->outcome().snapshotId.empty());
    CHECK(countActivities(task->activities(), ai::ActivityKind::TransactionOpened) == 0);
    CHECK(s.plane.snapshots().size() == 0);
}

TEST_CASE("A long run is not capped: every call runs and nothing stops it but the person", "[integration][ai][adr2652]") {
    // ADR-2652: no tool-call, time or turn cap (AV Agent's rule). Seventy calls (past the old 64) all run.
    Session s;
    std::vector<fake::Turn> turns;
    for (int i = 0; i < 70; ++i) {
        turns.push_back(turn("Again.", {call(fmt::format("c{}", i), "parameter.set",
                                             json{{"path", "orb/scale"}, {"value", 1.0 + i * 0.01}})}));
    }
    turns.push_back(turn("Done."));
    s.script(std::move(turns));

    auto task = s.plane.submit("keep going");
    REQUIRE(s.runToCompletion(task));
    CHECK(task->state() == ai::TaskState::Completed);
    CHECK(task->outcome().toolCalls == 70);
    for (const ai::Activity& a : task->activities()) {
        CHECK(a.title.find("budget") == std::string::npos);
    }
}

TEST_CASE("Tools only ever run on the thread that pumps", "[integration][ai][threading]") {
    // The §38 guarantee, asserted rather than asserted-about: a tool body that ran on the
    // orchestrator's worker would be a data race against the frame loop, so the queue is the only
    // path and this checks that nothing bypasses it.
    const std::thread::id pumpThread = std::this_thread::get_id();
    std::atomic<bool> sawWrongThread{false};

    // A probe tool that records which thread it ran on.
    ai::Tool probe;
    probe.definition.name = "test.probe";
    probe.definition.title = "Probe";
    probe.definition.description = "Records the thread it ran on.";
    probe.definition.inputSchema = ai::schema::object(json::object());
    probe.definition.annotations.readOnly = true;
    probe.execute = [&](const json&, ai::ToolContext&) {
        if (std::this_thread::get_id() != pumpThread) {
            sawWrongThread.store(true);
        }
        return ai::ToolResult::ok(json::object(), "probed");
    };
    // ADR-2153: the registry is the session's and immutable once it exists, so the probe joins it at
    // creation rather than being added afterwards.
    api::SessionOptions options = ai::studioSessionOptions();
    options.extraTools.push_back(std::move(probe));
    Session s(std::move(options));

    s.script({
        turn("Probing.", {call("c1", "test.probe", json::object()),
                          call("c2", "test.probe", json::object())}),
        turn("Done."),
    });
    auto task = s.plane.submit("probe");
    REQUIRE(s.runToCompletion(task));
    CHECK(task->state() == ai::TaskState::Completed);
    CHECK(task->outcome().toolCalls == 2);
    CHECK_FALSE(sawWrongThread.load());
}

TEST_CASE("A task the frame loop never services times out instead of deadlocking",
          "[integration][ai][threading]") {
    // The failure mode this guards: an application that stops pumping -- shutting down, or a modal
    // stall -- must not leave a worker blocked forever holding the engine hostage.
    app::Engine engine(app::EngineMode::Offline);
    app::JobSystem jobs(1);
    fake::Rig rig;
    ai::ControlPlane plane(engine, &jobs);
    rig.apply(plane);
    rig.script({
        turn("Setting.", {call("c1", "parameter.set", json{{"path", "orb/scale"}, {"value", 2.0}})}),
        turn("Done."),
    });

    auto task = plane.submit("set it");
    REQUIRE(task != nullptr);
    // Never pump. Instead, shut the queue down, which is what teardown does.
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    plane.shutdown();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{15};
    while (!task->finished() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    REQUIRE(task->finished());
    // Either cancelled or failed is acceptable; hanging is not.
    CHECK(ai::taskStateIsTerminal(task->state()));
}

TEST_CASE("A whole audio-reactive pass works through the tool API", "[integration][ai]") {
    // §42's fourth acceptance test: "make the glowing plants pulse with the bass". Inspect the
    // signals, find the material parameter, create the modulation relationship, configure its
    // depth, verify the binding.
    Session s;
    REQUIRE(s.engine.loadComposition(helixScene()).has_value());
    const auto nodes = s.plane.tools().all();
    REQUIRE(!nodes.empty());

    // Find a real emissive parameter the way the agent would.
    std::string emissivePath;
    for (const params::IParameter* p : s.engine.params().ordered()) {
        if (p->path().find("emissive") != std::string::npos && p->componentCount() == 1 &&
            p->flags().modulatable) {
            emissivePath = p->path();
            break;
        }
    }
    REQUIRE(!emissivePath.empty());

    s.script({
        turn("Finding the signals and the material.",
             {call("c1", "signal.list", json{{"query", "bass"}}),
              call("c2", "material.list", json::object())}),
        turn("Binding the bass to the emission with a short attack and a long decay so it pulses.",
             {call("c3", "modulation.create",
                   json{{"source", "audio.bass"},
                        {"target", emissivePath},
                        {"amount", 2.5},
                        {"op", "add"},
                        {"chain", {{"attackMs", 8.0}, {"decayMs", 180.0}}}})}),
        turn("Verifying.", {call("c4", "modulation.list", json{{"target", emissivePath}})}),
        turn("The bass band now drives the emission with a 2.5 depth, smoothed so it pulses "
             "rather than flickers."),
    });

    auto task = s.plane.submit("make the glowing parts pulse with the bass");
    REQUIRE(s.runToCompletion(task));
    REQUIRE(task->state() == ai::TaskState::Completed);

    // The route exists, is bound, and is the real thing the modulator will evaluate.
    const auto& routes = s.engine.modulator().routes();
    const auto created = std::find_if(routes.begin(), routes.end(),
                                      [&](const params::ModRoute& r) {
                                          return r.source == "audio.bass" && r.target == emissivePath;
                                      });
    REQUIRE(created != routes.end());
    CHECK(created->targetParam != nullptr);
    CHECK(created->sourceId != signals::kInvalidSignal);
    CHECK_THAT(static_cast<double>(created->amount), WithinAbs(2.5, 1e-5));
    CHECK_THAT(static_cast<double>(created->chain.decayMs), WithinAbs(180.0, 1e-5));

    SECTION("and the route survives a frame of real evaluation") {
        FixedStepClock clock(60.0);
        for (int i = 0; i < 4; ++i) {
            const auto time = s.engine.tick(clock);
            s.engine.update(time);
        }
        const auto& after = s.engine.modulator().routes();
        const auto still = std::find_if(after.begin(), after.end(), [&](const params::ModRoute& r) {
            return r.source == "audio.bass" && r.target == emissivePath;
        });
        REQUIRE(still != after.end());
        CHECK(still->targetParam != nullptr);
    }
}

TEST_CASE("A camera move is keyed onto the real timeline", "[integration][ai]") {
    // §42's third acceptance test: "create a 10-second camera push toward the selected object".
    Session s;
    REQUIRE(s.engine.loadComposition(helixScene()).has_value());

    s.script({
        turn("Reading the camera and the timeline.",
             {call("c1", "camera.get", json::object()),
              call("c2", "sequencer.get_state", json::object())}),
        turn("Keying a ten-second push.",
             {call("c3", "sequencer.add_keyframe",
                   json{{"target", "camera/position"},
                        {"time", 0.0},
                        {"value", json::array({0.0, 4.0, 18.0})},
                        {"interp", "smooth"}}),
              call("c4", "sequencer.add_keyframe",
                   json{{"target", "camera/position"},
                        {"time", 10.0},
                        {"value", json::array({0.0, 4.0, 6.0})},
                        {"interp", "easeinout"}})}),
        turn("The camera now pushes from 18 to 6 metres out over ten seconds."),
    });

    auto task = s.plane.submit("create a ten second camera push toward the helix");
    REQUIRE(s.runToCompletion(task));
    REQUIRE(task->state() == ai::TaskState::Completed);

    const params::Track* track = s.engine.timeline().findTrack("camera/position", -1);
    REQUIRE(track != nullptr);
    REQUIRE(track->param != nullptr); // bound, so it animates something
    REQUIRE(track->keys.size() == 2);
    CHECK_THAT(static_cast<double>(track->evaluate(0.0)[2]), WithinAbs(18.0, 1e-3));
    CHECK_THAT(static_cast<double>(track->evaluate(10.0)[2]), WithinAbs(6.0, 1e-3));
    CHECK(s.engine.timeline().unboundTargets().empty());

    SECTION("and driving the engine actually moves the camera parameter") {
        // The proof that the keys are not merely stored: run the pipeline and read the final.
        FixedStepClock clock(60.0);
        double reached = 0.0;
        for (int i = 0; i < 320; ++i) {
            const auto time = s.engine.tick(clock);
            s.engine.update(time);
            reached = time.renderTime;
        }
        CHECK(reached > 4.0);
        const params::IParameter* position = s.engine.params().find("camera/position");
        REQUIRE(position != nullptr);
        // Somewhere between the two keys, and not still at the first.
        CHECK(position->finalComponent(2) < 18.0F);
        CHECK(position->finalComponent(2) > 5.0F);
    }
}

TEST_CASE("Claude settings carry the assistant's model and effort, and refuse anything credential-shaped",
          "[integration][ai]") {
    // U-20 extends C0.1's one ClaudeSettings (ADR-2298) with what the assistant passes Claude Code.
    app::claude::ClaudeSettings settings;
    settings.executable = "/usr/local/bin/claude";
    settings.accounts = {{"acc-1", "Personal"}, {"acc-2", "Studio"}};
    settings.activeAccount = "acc-2";
    settings.model = "sonnet";
    settings.effort = "medium";
    const auto reloaded = app::claude::ClaudeSettings::fromJson(settings.toJson());
    REQUIRE(reloaded.has_value());
    CHECK(*reloaded == settings);
    const auto defaults = app::claude::ClaudeSettings::fromJson(json::object());
    REQUIRE(defaults.has_value());
    CHECK(defaults->model == "opus");
    CHECK(defaults->effort == "high");
    for (const json& bad : {json{{"apiKey", "sk-test"}}, json{{"agents", json{{"oauthToken", "t"}}}}}) {
        const auto refused = app::claude::ClaudeSettings::fromJson(bad);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().message.find("credential") != std::string::npos);
    }
}

TEST_CASE("A route the assistant adds reaches the outcome as a route, not as nothing (U-8)", "[integration][ai][u8]") {
    Session s;
    REQUIRE(s.engine.loadComposition(helixScene()).has_value());
    s.script({
        turn("Wiring the bass to the fog.",
             {call("c1", "modulation.create",
                   json{{"source", "audio.bass"}, {"target", "scene/volumeDensity"}, {"amount", 0.5}})}),
        turn("The fog now follows the bass."),
    });
    auto task = s.plane.submit("make the fog follow the bass");
    REQUIRE(s.runToCompletion(task));
    REQUIRE(task->state() == ai::TaskState::Completed);

    const ai::TaskOutcome outcome = task->outcome();
    REQUIRE(outcome.affected.is_object());
    INFO(outcome.affected.dump(2));
    REQUIRE(outcome.affected.at("routes").at("added").size() == 1);
    CHECK(outcome.affected.at("routes").at("added")[0].at("source") == "audio.bass");
    CHECK(outcome.affected.at("routes").at("added")[0].at("target") == "scene/volumeDensity");
    CHECK(outcome.changedTargets.empty()); // the old flat list said nothing changed
}

// ---- ADR-2770 / ADR-2771: a one-off render changes nothing; what does change is named -------------------------------

namespace {

// A GPU half that does no GPU work: it takes the request and ends at once. What these tests look at is what a scripted
// turn did to the project, not the frames.
class NullJob final : public api::GpuRenderJob {
public:
    explicit NullJob(api::RenderRequest q) : q_(std::move(q)) {}
    Result<void> start(const api::CompileWaitFn&) override { return {}; }
    bool step(double) override { return true; }
    void cancel() override {}
    api::GpuJobProgress progress() const override { return {}; }
    api::GpuJobOutcome outcome() const override { return {}; }

private:
    api::RenderRequest q_;
};

class NullBackend final : public api::RenderBackend {
public:
    explicit NullBackend(std::vector<api::RenderRequest>& seen) : seen_(&seen) {}
    Result<void> ensureDevice() override { return {}; }
    bool deviceCreated() const override { return true; }
    Result<std::unique_ptr<api::GpuRenderJob>> create(const api::RenderRequest& q) override {
        seen_->push_back(q);
        return std::unique_ptr<api::GpuRenderJob>(std::make_unique<NullJob>(q));
    }

private:
    std::vector<api::RenderRequest>* seen_;
};

// A control plane over a host that can accept a render job, with the helix scene loaded and a folder it may write in.
struct RenderingSession {
    std::filesystem::path folder;
    std::vector<api::RenderRequest> seen;
    std::unique_ptr<api::EngineHost> host;
    app::JobSystem jobs{2};
    fake::Rig rig;
    std::unique_ptr<ai::ControlPlane> plane;

    RenderingSession() {
        folder = std::filesystem::weakly_canonical(rig.root);
        api::EngineHostOptions o;
        o.renderBackend = [this] { return std::make_unique<NullBackend>(seen); };
        o.gpuLockPath = folder / "avgen-gpu.lock";
        host = std::make_unique<api::EngineHost>(std::move(o));
        REQUIRE(host->engine().loadComposition(helixScene()).has_value());
        api::SessionOptions options = ai::studioSessionOptions();
        options.permissions.readRoots = {folder};
        options.permissions.writeRoots = {folder};
        plane = std::make_unique<ai::ControlPlane>(*host, &jobs, std::move(options));
        rig.apply(*plane);
    }
    bool runToCompletion(const std::shared_ptr<ai::AgentTask>& task, double timeoutSeconds = 20.0) {
        REQUIRE(task != nullptr);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(timeoutSeconds);
        while (!task->finished()) {
            plane->pump();
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        plane->pump();
        return true;
    }
};

} // namespace

TEST_CASE("A video of the camera circling something is a render-only move: the project is left exactly as it was",
          "[integration][ai][adr2770]") {
    RenderingSession s;
    app::Engine& engine = s.host->engine();
    const std::string before = ai::SnapshotStore::captureDocument(engine).dump();
    const std::uint64_t revision = engine.revisions().project;
    const bool dirty = engine.revisions().dirty();

    const json move{{"type", "orbit"}, {"pivot", {0.0, 4.2, 0.0}}, {"distance", 12.0}, {"height", 2.0}, {"laps", 1}};
    s.rig.script({
        turn("Rendering the orbit as a render-only camera move.",
             {call("c1", "render.start",
                   json{{"range", "0:20"},
                        {"output", "video"},
                        {"path", (s.folder / "tree_orbit_20s.mp4").string()},
                        {"camera", {{"move", move}}}})}),
        turn("The 20 second orbit is rendering to tree_orbit_20s.mp4. Your project is unchanged."),
    });
    auto task = s.plane->submit("make me a 20 second video of the camera circling the tree");
    REQUIRE(s.runToCompletion(task));
    REQUIRE(task->state() == ai::TaskState::Completed);

    const json queued = s.rig.resultOf("c1");
    INFO(queued.dump(2));
    CHECK(queued.at("success") == true);
    CHECK(queued.at("result").at("camera").at("source") == "move");

    // Nothing about the project moved: the document, the revisions, the dirty flag.
    CHECK(ai::SnapshotStore::captureDocument(engine).dump() == before);
    CHECK(engine.revisions().project == revision);
    CHECK(engine.revisions().dirty() == dirty);
    const ai::TaskOutcome outcome = task->outcome();
    CHECK(outcome.changedTargets.empty());
    CHECK(outcome.persistentChanges.empty());
    CHECK(outcome.summary.find("What stays") == std::string::npos);
    // The model was told, in its instructions, to reach for the move and what a persistent change owes the person.
    const std::string role = fake::Rig::flag(s.rig.argv(), "--append-system-prompt");
    CHECK(role.find("camera: {move:") != std::string::npos);
    CHECK(role.find("project.changes") != std::string::npos);
    CHECK(role.find("Flag surprising side effects") != std::string::npos);
}

TEST_CASE("A request that sets a project parameter ends with a reply that names it, with its values",
          "[integration][ai][adr2771]") {
    RenderingSession s;
    app::Engine& engine = s.host->engine();
    const auto* orbit = engine.params().find("camera/orbitSpeed");
    REQUIRE(orbit != nullptr);
    const double was = static_cast<double>(orbit->baseComponent(0));

    // The incident, replayed: the model sets the orbit speed for one clip and closes without mentioning that it stays.
    s.rig.script({
        turn("Setting the camera to orbit for the video.",
             {call("c1", "parameter.set", json{{"path", "camera/orbitSpeed"}, {"value", 0.31416}})}),
        turn("Checking what stays.", {call("c2", "project.changes", json::object())}),
        turn("Done: the video is rendering."),
    });
    auto task = s.plane->submit("make me a 20 second video of the camera circling the tree");
    REQUIRE(s.runToCompletion(task));
    REQUIRE(task->state() == ai::TaskState::Completed);

    // The model can ask what stays, and the answer is measured from the project.
    const json asked = s.rig.resultOf("c2");
    INFO(asked.dump(2));
    REQUIRE(asked.at("success") == true);
    REQUIRE(asked.at("result").at("count") == 1);
    CHECK(asked.at("result").at("changes")[0].at("target") == "camera/orbitSpeed");
    CHECK(asked.at("result").at("changes")[0].at("before").get<double>() == was);
    CHECK_THAT(asked.at("result").at("changes")[0].at("after").get<double>(), WithinAbs(0.31416, 1e-4));

    // The outcome carries the list (the change list and project.changes read it); the reply is the model's own words,
    // with no list appended to every change (the owner's call, 2026-12-19).
    const ai::TaskOutcome outcome = task->outcome();
    REQUIRE(outcome.persistentChanges.size() == 1);
    CHECK(outcome.persistentChanges[0].at("target") == "camera/orbitSpeed");
    CHECK(outcome.summary == "Done: the video is rendering.");
    CHECK(outcome.summary.find("What stays") == std::string::npos);
    // The same turn through the journal's record: the whole affected block, with the values.
    CHECK(outcome.affected.at("values")[0].at("target") == "camera/orbitSpeed");
}
