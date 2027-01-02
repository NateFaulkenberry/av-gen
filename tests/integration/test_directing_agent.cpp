// The Director through the AI control plane: semantic tools, the approval gate, and the commit
// (ADR-757, director-system-progress.md Slice 1.5; spec §19, §34, §45-§47).
//
// Everything but the model's judgement is real: the fake `claude` (tests/tools/fake_claude.cpp) stands in for the
// model (spec section 38: the suite never depends on a real LLM) through the real Claude Code bridge, and every tool
// runs against a real engine.

#include "ai/control_plane.hpp"
#include "ai/director_tools.hpp"
#include "integration/fake_claude_rig.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/directing_record.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "directing/plan.hpp"
#include "entity/entity.hpp"
#include "support/project_round_trip.hpp"
#include "world/hero.hpp"

#include "support/project_assets.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <thread>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fake::Call call(std::string id, std::string name, json args) {
    return fake::Call{std::move(id), std::move(name), std::move(args)};
}

json benchmarkPlan() {
    return testsupport::readJson(fs::path(AVGEN_SOURCE_DIR) / "tests/data/directing/rook_umbra.plan.json");
}

json smallPlan() {
    return json::parse(R"({
      "schemaVersion": 1, "id": "small", "title": "Small", "tier": "baked",
      "subjects": [{"alias": "stone", "text": "the stone hero"}],
      "shots": [{"key": "est", "name": "establish", "start": "0:10", "durationSeconds": 4,
                 "subject": "stone", "locked": true, "camera": [{"move": "push_in"}]}],
      "markers": [{"key": "drop", "name": "drop", "at": "0:12.5"}]
    })");
}

// A control plane over a real engine, with the editor's history sink installed as the app does.
struct Session {
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    ai::ControlPlane plane{engine, &jobs};
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;

    Session() {
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
        plane.setTransactionSink(sink.get());
        rig.apply(plane);
    }
    ~Session() { plane.shutdown(); }

    void smallScene() {
        engine.newComposition();
        scene::CompositionNode node;
        node.name = "stone";
        node.kind = scene::NodeKind::Group;
        node.transform.position = glm::vec3(10.0f, 0.0f, 3.0f);
        REQUIRE(engine.addNode(std::move(node)).has_value());
        world::HeroPoint stone;
        stone.name = "stone";
        stone.position = glm::vec3(10.0f, 0.0f, 3.0f);
        stone.radius = 1.5f;
        stone.height = 3.0f;
        REQUIRE(engine.composition()->setHeroes({stone}).has_value());
    }

    fake::Rig rig;
    void script(const std::vector<fake::Turn>& turns) { rig.script(turns); }
    // What the model was sent back for a tool call, by call id.
    json resultOf(const std::string& id) const { return rig.resultOf(id); }

    // Services the main-thread queue until the task reaches `state` or finishes.
    bool runUntil(const std::shared_ptr<ai::AgentTask>& task, ai::TaskState state, double seconds = 30.0) {
        REQUIRE(task != nullptr);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (task->state() != state && !task->finished()) {
            plane.pump();
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        plane.pump();
        if (task->state() != state) {
            std::string trail;
            for (const ai::Activity& a : task->activities()) {
                trail += std::string(ai::activityKindName(a.kind)) + ":" + a.title + " [" + a.detail.substr(0, 300) + "] | ";
            }
            UNSCOPED_INFO("state " << ai::taskStateName(task->state()) << "; error: " << task->outcome().error
                                   << "; activities: " << trail);
        }
        return task->state() == state;
    }

    std::shared_ptr<ai::AgentTask> propose(json plan, std::string prompt = "propose it") {
        script({fake::Turn{"Proposing.", {call("p1", "director.propose_plan", json{{"plan", std::move(plan)}})}},
                fake::Turn{"Here is the plan; approve it to apply.", {}}});
        auto task = plane.submit(std::move(prompt));
        REQUIRE(runUntil(task, ai::TaskState::AwaitingApproval));
        return task;
    }
};

} // namespace

TEST_CASE("Stop declines a proposal that waits for approval, and nothing is written", "[directing][agent][golive]") {
    for (const bool keep : {true, false}) {
        Session s;
        s.smallScene();
        auto task = s.propose(smallPlan());
        REQUIRE(s.plane.stopCurrentTask(keep));
        CHECK(task->state() == ai::TaskState::Rejected);
        CHECK(s.engine.directingPlans().empty());
        CHECK_FALSE(s.plane.stopCurrentTask(keep));
    }
}

TEST_CASE("the Rook/Umbra request: inspected, proposed, waited on, approved, one undo",
          "[directing][agent][integration][benchmark]") {
    Session s;
    REQUIRE(s.engine.loadProject(fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures/landscape/glowmere-valley-2-multicam.json"));
    const json sequenceBefore = s.engine.sequence().toJson();
    const json camerasBefore = s.engine.composition()->cameraDirection().toJson();

    s.script({
        fake::Turn{"Finding who and when.",
                         {call("i1", "director.inspect_subject", json{{"name", "Rook"}}),
                          call("i2", "director.inspect_subject", json{{"name", "Umbra"}}),
                          call("i3", "director.inspect_subject", json{{"name", "the Umbra hero mushroom"}}),
                          call("i4", "director.resolve_time", json{{"text", "1:30"}}),
                          call("i5", "director.inspect_capabilities", json{{"subject", "rook"}})}},
        fake::Turn{"Proposing the shot.", {call("p1", "director.propose_plan", json{{"plan", benchmarkPlan()}})}},
        fake::Turn{"Rook has no backflip, and his jump cannot clear Umbra. I proposed the shot and the "
                         "low-angle chase; approve it to apply.",
                         {}},
    });
    auto task = s.plane.submit("At 1:30, create a 5-second shot where Rook backflips over the Umbra hero mushroom");
    REQUIRE(s.runUntil(task, ai::TaskState::AwaitingApproval));

    // 1-4, as the model saw them: Rook resolved with his capabilities, Umbra ambiguous (never
    // silently chosen), the Umbra hero resolved, 1:30 placed by the engine.
    INFO(s.resultOf("i2").dump(2));
    CHECK(s.resultOf("i1")["result"]["status"] == "resolved");
    CHECK(s.resultOf("i1")["result"]["subject"]["id"] == "rook");
    CHECK(s.resultOf("i1")["result"].contains("capabilities"));
    CHECK(s.resultOf("i2")["result"]["status"] == "ambiguous");
    CHECK(s.resultOf("i2")["result"]["candidates"].size() >= 2);
    CHECK(s.resultOf("i3")["result"]["subject"]["id"] == "umbra-cap");
    CHECK(s.resultOf("i3")["result"]["effects"][0]["id"] == "umbra-cap-hero-pulse");
    CHECK(s.resultOf("i4")["result"]["seconds"] == 90.0);
    CHECK(s.resultOf("p1")["result"]["proposed"] == true);

    // 13: waiting, and nothing has changed.
    const auto proposal = task->proposal();
    REQUIRE(proposal);
    CHECK(proposal->planId == "rook-umbra");
    CHECK(proposal->diff.find("CAPABILITY_UNAVAILABLE: rook does not have a backflip capability") != std::string::npos);
    CHECK(proposal->diff.find("+ Shot \"rook-umbra\" 01:30.000-01:35.000") != std::string::npos);
    CHECK(s.engine.sequence().toJson() == sequenceBefore);
    CHECK(s.engine.composition()->cameraDirection().toJson() == camerasBefore);
    CHECK(s.engine.directingPlans().empty());
    CHECK(s.edits.history().undoSize() == 0);
    // A new request is refused while this one waits: approve or reject first.
    CHECK(s.plane.submit("something else") == nullptr);

    // 14: approved -- installed in one transaction, verified, one undo labelled with the request.
    REQUIRE(s.plane.approveCurrentTask());
    CHECK(task->state() == ai::TaskState::Completed);
    const ai::TaskOutcome outcome = task->outcome();
    INFO(outcome.error);
    CHECK(outcome.success);
    REQUIRE(s.engine.directingPlans().size() == 1);
    CHECK(s.engine.sequence().shotNamed("rook-umbra") != nullptr);
    REQUIRE(s.edits.history().undoSize() == 1);
    CHECK(s.edits.history().undoLabel() == task->prompt());
    CHECK(outcome.editState == s.edits.history().stateId());

    // 15: one undo takes it all back.
    REQUIRE(s.edits.execute(app::EditAction::Undo, s.engine));
    CHECK(s.engine.sequence().toJson() == sequenceBefore);
    CHECK(s.engine.composition()->cameraDirection().toJson() == camerasBefore);
    CHECK(s.engine.directingPlans().empty());
}

TEST_CASE("a rejected plan changes nothing, and the next request can proceed", "[directing][agent][integration]") {
    Session s;
    s.smallScene();
    const json before = s.engine.sequence().toJson();
    auto task = s.propose(smallPlan());
    REQUIRE(s.plane.rejectCurrentTask());
    CHECK(task->state() == ai::TaskState::Rejected);
    CHECK(task->outcome().rejected);
    CHECK(s.engine.sequence().toJson() == before);
    CHECK(s.engine.directingPlans().empty());
    CHECK(s.edits.history().undoSize() == 0);
    CHECK_FALSE(s.plane.approveCurrentTask()); // nothing waits any more

    s.script({fake::Turn{"Nothing to do.", {}}});
    auto next = s.plane.submit("hello");
    CHECK(next != nullptr);
    if (next) {
        CHECK(s.runUntil(next, ai::TaskState::Completed));
    }
}

TEST_CASE("cancelling a task that awaits approval declines it", "[directing][agent][integration]") {
    Session s;
    s.smallScene();
    auto task = s.propose(smallPlan());
    s.plane.cancelCurrentTask();
    CHECK(task->state() == ai::TaskState::Rejected);
    CHECK(s.engine.sequence().shots.empty());
}

TEST_CASE("approving a plan the project has moved under is refused, and changes nothing",
          "[directing][agent][integration]") {
    Session s;
    s.smallScene();
    auto task = s.propose(smallPlan());
    // The person adds a shot where the proposal's shot would go, after seeing the proposal.
    seq::Sequence edited = s.engine.sequence();
    seq::Shot theirs;
    theirs.name = "theirs";
    theirs.startSeconds = 11.0;
    theirs.durationSeconds = 1.0;
    edited.shots.push_back(theirs);
    REQUIRE(s.engine.setSequence(edited));
    const json afterTheirEdit = s.engine.sequence().toJson();

    REQUIRE(s.plane.approveCurrentTask());
    CHECK(task->state() == ai::TaskState::Failed);
    CHECK(task->outcome().error.find("changed after this plan was proposed") != std::string::npos);
    CHECK(s.engine.sequence().toJson() == afterTheirEdit);
    CHECK(s.engine.directingPlans().empty());
    CHECK(s.edits.history().undoSize() == 0);
}

TEST_CASE("a plan with nothing buildable is not proposed, and the task simply finishes",
          "[directing][agent][integration]") {
    Session s;
    s.smallScene();
    json impossible = smallPlan();
    impossible["subjects"][0]["text"] = "Nobody";
    impossible.erase("markers");
    s.script({fake::Turn{"Proposing.", {call("p1", "director.propose_plan", json{{"plan", impossible}})}},
              fake::Turn{"Nothing could be built.", {}}});
    auto task = s.plane.submit("do the impossible");
    REQUIRE(s.runUntil(task, ai::TaskState::Completed));
    CHECK_FALSE(task->proposal());
    CHECK(s.engine.sequence().shots.empty());
}

TEST_CASE("the Director tools declare themselves honestly", "[directing][agent][ai]") {
    ai::ToolRegistry registry;
    ai::registerDirectorTools(registry);
    std::size_t count = 0;
    for (const ai::Tool* tool : registry.all()) {
        INFO(tool->definition.name);
        CHECK(tool->definition.domain() == "director");
        // No Director tool changes the project itself: the only way content lands is an approval.
        CHECK_FALSE(tool->definition.annotations.mutatesProject);
        ++count;
    }
    // ADR-765 added director.record_plan, ADR-767 director.watch_events, ADR-927
    // director.propose_reactivity (which only looks: it returns a plan to propose), ADR-931
    // director.evaluate and director.compare.
    CHECK(count == 12);
    // ADR-931's autonomy policy: evaluating renders a scratch copy and keeps a record; it neither
    // proposes nor changes the project, so the approval gate is not in front of every iteration.
    const ai::Tool* evaluate = registry.find("director.evaluate");
    REQUIRE(evaluate != nullptr);
    CHECK_FALSE(evaluate->definition.annotations.requiresApproval);
    CHECK_FALSE(evaluate->definition.annotations.readOnly); // it keeps the report
    CHECK(evaluate->definition.annotations.expensive);
    const ai::Tool* compare = registry.find("director.compare");
    REQUIRE(compare != nullptr);
    CHECK(compare->definition.annotations.readOnly);
    const ai::Tool* watch = registry.find("director.watch_events");
    REQUIRE(watch != nullptr);
    CHECK_FALSE(watch->definition.annotations.requiresApproval); // it only looks
    const ai::Tool* propose = registry.find("director.propose_plan");
    REQUIRE(propose != nullptr);
    CHECK(propose->definition.annotations.requiresApproval);
    const ai::Tool* record = registry.find("director.record_plan");
    REQUIRE(record != nullptr);
    CHECK(record->definition.annotations.requiresApproval); // it proposes; the person approves
    CHECK_FALSE(record->definition.annotations.deterministic); // what the characters did is theirs
    CHECK(registry.find("director.apply_plan") == nullptr); // applying is the person's act

    app::Engine engine(app::EngineMode::Offline);
    ai::ToolContext ctx(engine);
    const ai::ToolResult schema = registry.invoke("director.plan_schema", json::object(), ctx);
    REQUIRE(schema.success);
    CHECK(schema.value["fields"]["shots"][0]["camera"][0]["move"] == json(directing::cameraMoveNames()));
}

TEST_CASE("the assistant asks for a recording; the host records, and the person approves the recorded plan",
          "[directing][agent][record]") {
    testsupport::skipUnlessGlowmereBenchmarkAssetsPresent();
    // ADR-765: `director.record_plan` goes through the host's hook and the approval gate. The
    // fake `claude` stands in for the model; every tool and the recorder are real.
    Session s;
    REQUIRE(s.engine.loadProject(fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures/landscape/glowmere-valley-2-multicam.json"));
    const json goal = testsupport::readJson(fs::path(AVGEN_SOURCE_DIR) /
                                            "tests/data/directing/goal_proposal.ai-script.json")["turns"][0]["toolCalls"][0]
                          ["arguments"]["plan"];
    const json sequenceBefore = s.engine.sequence().toJson();

    SECTION("with no recorder installed, the tool says so and nothing is proposed") {
        s.script({fake::Turn{"Recording.", {call("r1", "director.record_plan", json{{"plan", goal}})}},
                  fake::Turn{"It could not be recorded.", {}}});
        auto task = s.plane.submit("record Rook's walk");
        REQUIRE(s.runUntil(task, ai::TaskState::Completed));
        CHECK_FALSE(task->proposal().has_value());
        CHECK(s.resultOf("r1")["success"] == false);
        CHECK(s.resultOf("r1")["error"]["code"] == "UNAVAILABLE");
    }
    SECTION("with the host's recorder: recorded, proposed, approved as one undo") {
        s.plane.setRecordingHook(app::makeRecordingHook());
        s.script({fake::Turn{"Recording Rook's walk so the flash can be timed.",
                                   {call("r1", "director.record_plan", json{{"plan", goal}})}},
                  fake::Turn{"Recorded; approve to apply.", {}}});
        auto task = s.plane.submit("Record Rook's walk to the Lantern and flash when he arrives");
        REQUIRE(s.runUntil(task, ai::TaskState::AwaitingApproval, 180.0));
        INFO(s.resultOf("r1").dump(2));
        CHECK(s.resultOf("r1")["result"]["recorded"] == true);
        CHECK(s.resultOf("r1")["result"]["tier"] == "baked");
        // Progress was reported while it ran (the phases), and nothing changed in the project.
        const auto activities = task->activities();
        CHECK(std::count_if(activities.begin(), activities.end(), [](const ai::Activity& a) {
                  return a.kind == ai::ActivityKind::ToolProgress && a.title == "director.record_plan";
              }) >= 2);
        CHECK(s.engine.sequence().toJson() == sequenceBefore);
        CHECK(s.edits.history().undoSize() == 0);
        const auto proposal = task->proposal();
        REQUIRE(proposal);
        CHECK(proposal->plan["tier"] == "baked");
        CHECK(proposal->plan["performances"][0].contains("recording"));
        CHECK(proposal->diff.find("as recorded") != std::string::npos);
        CHECK(proposal->diff.find("+ Cue scene/brightness") != std::string::npos); // timed by the recording

        REQUIRE(s.plane.approveCurrentTask());
        CHECK(task->outcome().success);
        REQUIRE(s.edits.history().undoSize() == 1);
        CHECK(s.edits.history().undoLabel() == task->prompt());
        REQUIRE(s.engine.directingPlans().size() == 1);
        CHECK(s.engine.directingPlans()[0].tier == directing::Tier::Baked);
        REQUIRE(s.edits.execute(app::EditAction::Undo, s.engine));
        CHECK(s.engine.sequence().toJson() == sequenceBefore);
    }
}

TEST_CASE("event-driven: the assistant watches the film, proposes on what happens in it, and the person approves",
          "[directing][agent][events]") {
    testsupport::skipUnlessGlowmereBenchmarkAssetsPresent();
    // ADR-767. The model never copies a time: it watches, then writes {"event": ...}; the tool
    // attaches the observation it got, and the plan's times are placed from that.
    Session s;
    REQUIRE(s.engine.loadProject(fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures/landscape/glowmere-valley-2-multicam.json"));
    s.plane.setWatchHook(app::makeWatchHook());
    const json plan = json::parse(R"({"schemaVersion": 1, "id": "beams", "title": "Mark the second beam", "tier": "baked",
        "subjects": [{"alias": "visitor", "text": "the visitor", "hint": "hero"}],
        "markers": [{"key": "beam2", "name": "second beam", "at": {"event": "abduction/beam", "subject": "visitor", "occurrence": 2}}]})");
    s.script({fake::Turn{"Watching the first half-minute for what the saucer does.",
                               {call("w1", "director.watch_events", json{{"untilSeconds", 30}})}},
              fake::Turn{"It beams twice; marking the second.", {call("p1", "director.propose_plan", json{{"plan", plan}})}},
              fake::Turn{"Marked; approve to apply.", {}}});
    auto task = s.plane.submit("Put a marker on the second time the saucer beams someone up");
    REQUIRE(s.runUntil(task, ai::TaskState::AwaitingApproval, 180.0));
    const json watched = s.resultOf("w1")["result"];
    INFO(watched.dump().substr(0, 400));
    REQUIRE(watched.contains("observation"));
    double second = -1.0;
    int beams = 0;
    for (const json& e : watched["observation"]["events"]) {
        if (e["name"] == "abduction/beam" && e.value("subject", "") == "visitor" && ++beams == 2) {
            second = e["seconds"].get<double>();
        }
    }
    REQUIRE(second > 0.0);
    const auto proposal = task->proposal();
    REQUIRE(proposal);
    CHECK(proposal->plan.contains("observation")); // attached for the model, and kept as the times' source
    CHECK(proposal->diff.find("second beam") != std::string::npos);

    REQUIRE(s.plane.approveCurrentTask());
    CHECK(task->outcome().success);
    const auto& markers = s.engine.sequence().markers;
    const auto m = std::find_if(markers.begin(), markers.end(), [](const seq::Marker& x) { return x.name == "second beam"; });
    REQUIRE(m != markers.end());
    CHECK(m->timeSeconds == second);
    REQUIRE(s.engine.directingPlans().size() == 1);
    CHECK(s.engine.directingPlans()[0].observation.has_value());
}

TEST_CASE("Modify revises the waiting plan from a follow-up; Regenerate asks again; each ends at the gate",
          "[directing][agent][modify]") {
    // ADR-770. The waiting task is declined as superseded and a new one proposes; the follow-up is
    // briefed with the waiting plan so the revision keeps its id. The fake `claude` plays the model.
    Session s;
    s.smallScene();
    json revised = smallPlan();
    revised["shots"][0]["durationSeconds"] = 6; // "hold it longer"
    json fresh = smallPlan();
    fresh["markers"][0]["at"] = "0:13";
    s.script({fake::Turn{"Proposing.", {call("p1", "director.propose_plan", json{{"plan", smallPlan()}})}},
              fake::Turn{"Approve to apply.", {}},
              fake::Turn{"Holding the shot longer.", {call("p2", "director.propose_plan", json{{"plan", revised}})}},
              fake::Turn{"Revised; approve to apply.", {}},
              fake::Turn{"A different take.", {call("p3", "director.propose_plan", json{{"plan", fresh}})}},
              fake::Turn{"Approve to apply.", {}}});
    auto first = s.plane.submit("establish the stone at 0:10 and mark 0:12.5");
    REQUIRE(s.runUntil(first, ai::TaskState::AwaitingApproval));

    // Modify: the first is declined as superseded; the second is briefed with the plan and revises it.
    auto second = s.plane.modifyCurrentTask("hold the shot a little longer");
    REQUIRE(second != nullptr);
    CHECK(first->state() == ai::TaskState::Rejected);
    CHECK(second->prompt() == "hold the shot a little longer"); // the person's words, and the undo's label
    CHECK(second->briefing().find("keep its id 'small'") != std::string::npos);
    CHECK(second->briefing().find("\"id\":\"small\"") != std::string::npos);
    REQUIRE(s.runUntil(second, ai::TaskState::AwaitingApproval));
    // The model saw the briefing (the waiting plan), not only the three words.
    bool briefed = false;
    for (const std::string& m : s.rig.userMessages()) {
        briefed = briefed || m.find("This modifies the proposal waiting for approval") != std::string::npos;
    }
    CHECK(briefed);
    REQUIRE(second->proposal());
    CHECK(second->proposal()->planId == "small");
    CHECK(second->proposal()->diff.find("00:10.000-00:16.000") != std::string::npos);
    CHECK(s.engine.directingPlans().empty()); // nothing applied yet

    // Regenerate: the original request again, briefed that the last proposal was not wanted.
    auto third = s.plane.regenerateCurrentTask();
    REQUIRE(third != nullptr);
    CHECK(second->state() == ai::TaskState::Rejected);
    CHECK(third->prompt() == "establish the stone at 0:10 and mark 0:12.5"); // the chain's original request
    REQUIRE(s.runUntil(third, ai::TaskState::AwaitingApproval));
    REQUIRE(third->proposal());

    // And the gate is the same: approve, one undo labelled with the request.
    REQUIRE(s.plane.approveCurrentTask());
    CHECK(s.edits.history().undoSize() == 1);
    CHECK(s.edits.history().undoLabel() == third->prompt());
    REQUIRE(s.engine.directingPlans().size() == 1);
    CHECK(s.engine.directingPlans()[0].id == "small");
    // Modify and Regenerate need a waiting proposal: with none, they do nothing.
    CHECK(s.plane.modifyCurrentTask("again") == nullptr);
    CHECK(s.plane.regenerateCurrentTask() == nullptr);
}
