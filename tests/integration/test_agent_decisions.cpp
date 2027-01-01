// U-4 (ADR-2391): decision gates and holds on the assistant's task, through the real bridge with the fake `claude`
// (tests/integration/fake_claude_rig.hpp): the real attach endpoint, the real ToolRunner, the real control plane.
//
//   - a show that opens mid-task holds the task: its writes are refused (BUSY, details.field "hold"), reads still run,
//     the transaction stays open, the held time is not spent from the budget, the show ending does NOT resume it, and
//     the person's resume (or Stop, keeping or undoing the work) does;
//   - a refusal that is the person's to settle (unsaved work, a file that exists) is a decision: the call waits, with
//     no timeout, for an answer; the answer is applied (save, discard, replace) or refused as the person's "no";
//   - a destructive tool the transaction cannot undo is asked first;
//   - Stop works from every hold; every closed decision is a record.

#include "ai/control_plane.hpp"
#include "support/destructive_probe.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "integration/fake_claude_rig.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <thread>

#include <unistd.h>

using namespace avgen;
using Catch::Matchers::WithinAbs;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fake::Call setParam(std::string id, std::string path, double value) {
    return fake::Call{std::move(id), "parameter.set", json{{"path", std::move(path)}, {"value", value}}};
}

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_u4_" + name + "_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return fs::weakly_canonical(dir, ec);
}

api::SessionOptions optionsWithRoots(const fs::path& dir) {
    api::SessionOptions o = ai::studioSessionOptions();
    o.permissions.readRoots = {dir};
    o.permissions.writeRoots = {dir};
    o.extraTools.push_back(testsupport::destructiveProbeTool()); // ADR-2431: no catalogue tool is destructive and not undoable
    return o;
}

struct Rig {
    fs::path dir;
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    std::atomic<bool> show{false};
    std::mutex recordsMutex;
    std::vector<ai::DecisionRecord> records;

    explicit Rig(const std::string& name)
        : dir(freshDir(name)), plane(engine, &jobs, optionsWithRoots(dir)) {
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
        plane.setDecisionSink([this](const ai::DecisionRecord& r) {
            const std::lock_guard lock(recordsMutex);
            records.push_back(r);
        });
        plane.session().pump(); // this thread is the host thread
    }
    ~Rig() {
        plane.shutdown();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    double param(const char* path) { return static_cast<double>(engine.params().find(path)->baseComponent(0)); }

    api::CallResult setup(const std::string& tool, const json& args) {
        const api::CallResult r = plane.session().call(tool, args);
        INFO(tool << ": " << (r.error ? r.error->message : r.summary));
        REQUIRE(r.success);
        return r;
    }

    bool waitFor(const std::function<bool()>& condition, double seconds = 30.0) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (!condition()) {
            plane.pump();
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        plane.pump();
        return true;
    }
    bool runUntil(const std::shared_ptr<ai::AgentTask>& task, ai::TaskState state, double seconds = 30.0) {
        REQUIRE(task != nullptr);
        const bool ok = waitFor([&] { return task->state() == state || task->finished(); }, seconds);
        if (!ok || task->state() != state) {
            std::string trail;
            for (const ai::Activity& a : task->activities()) {
                trail += std::string(ai::activityKindName(a.kind)) + ":" + a.title + " [" + a.detail.substr(0, 200) + "] | ";
            }
            UNSCOPED_INFO("state " << ai::taskStateName(task->state()) << "; error: " << task->outcome().error
                                   << "; activities: " << trail);
        }
        return task->state() == state;
    }
    // The task's turn ended while its writes were held: parked, waiting for the person.
    bool parked(const std::shared_ptr<ai::AgentTask>& task) {
        return waitFor([&] {
            for (const ai::Activity& a : task->activities()) {
                if (a.kind == ai::ActivityKind::Hold && a.data.value("parked", false)) {
                    return true;
                }
            }
            return task->finished();
        });
    }
    std::vector<ai::DecisionRecord> closed() {
        const std::lock_guard lock(recordsMutex);
        return records;
    }
    json errorOf(const std::string& id) const {
        const json j = rig.resultOf(id);
        return j.is_object() ? j.value("error", json::object()) : json::object();
    }
    bool succeeded(const std::string& id) const {
        const json j = rig.resultOf(id);
        return j.is_object() && j.value("success", false);
    }
    // The fake's own record of whether Claude Code saw an error for the call (a tool it was never offered, say).
    bool sawToolError(const std::string& id) const {
        for (const json& rec : rig.records("tool_result")) {
            if (rec.value("id", "") == id) {
                return rec.value("isError", false);
            }
        }
        return false;
    }
};

std::string readText(const fs::path& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

} // namespace

TEST_CASE("A show that opens mid-task holds its writes; the show ending does not resume it, the person does",
          "[integration][ai][claude][u4]") {
    Rig r("show");
    REQUIRE(r.engine.loadComposition(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
    const double brightBefore = r.param("scene/brightness");
    r.rig.script({
        fake::Turn{"Denser first.", {setParam("c1", "scene/volumeDensity", 0.3)}},
        // The show opens while the model is thinking; its next write meets the hold.
        fake::Turn{"Brighter too.", {setParam("c2", "scene/brightness", 1.7)}, "", json{{"delayMs", 1500}}},
        fake::Turn{"I was held; stopping here."},
        // After the person resumes it.
        fake::Turn{"Continuing: brighter.", {setParam("c3", "scene/brightness", 1.9)}},
        fake::Turn{"Denser and brighter."},
    });
    auto task = r.plane.submit("denser and brighter");
    REQUIRE(r.waitFor([&] { return r.param("scene/volumeDensity") > 0.25; }));
    r.show = true; // an output window opens

    REQUIRE(r.runUntil(task, ai::TaskState::Held));
    auto hold = task->hold();
    REQUIRE(hold);
    CHECK(hold->reason == ai::TaskHold::Reason::Show);
    CHECK(hold->showReasons == std::vector<std::string>{"output"});
    CHECK_FALSE(hold->showEnded);
    CHECK_FALSE(hold->decision);

    // The model's second write is refused; it answers that it was held and its turn ends: the task is parked, not done.
    REQUIRE(r.parked(task));
    CHECK(task->state() == ai::TaskState::Held);
    CHECK_FALSE(task->finished());
    const json refusal = r.errorOf("c2");
    CHECK(refusal.value("code", "") == "BUSY");
    CHECK(refusal.at("details").value("field", "") == "hold");
    CHECK(refusal.at("details").value("reason", "") == "show");
    CHECK_THAT(r.param("scene/brightness"), WithinAbs(brightBefore, 1e-5)); // it did not run
    CHECK_THAT(r.param("scene/volumeDensity"), WithinAbs(0.3, 1e-5));       // the earlier write is still there
    CHECK(r.plane.runner().transactionOpen());                               // not committed, not rolled back
    CHECK(r.edits.history().undoSize() == 0);
    CHECK(task->hold()->refused == std::vector<std::string>{"parameter.set"});
    CHECK(r.plane.runner().heldSeconds() > 0.0);

    // session.info says so, for Studio's card.
    {
        const api::CallResult info = r.plane.session().call("session.info", json::object());
        REQUIRE(info.success);
        const json& a = info.result.at("assistant");
        CHECK(a.at("held") == true);
        CHECK(a.at("hold").at("reason") == "show");
        CHECK(a.at("task").at("state") == "Held");
    }

    // The person cannot resume into a running show; and the task does not run on by itself.
    CHECK_FALSE(r.plane.resumeCurrentTask());
    CHECK(task->state() == ai::TaskState::Held);

    // The show ends. The task STAYS held until the person resumes it.
    r.show = false;
    REQUIRE(r.waitFor([&] { return task->hold() && task->hold()->showEnded; }));
    r.waitFor([] { return false; }, 0.3);
    CHECK(task->state() == ai::TaskState::Held);
    CHECK_THAT(r.param("scene/brightness"), WithinAbs(brightBefore, 1e-5));

    REQUIRE(r.plane.resumeCurrentTask());
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    CHECK_THAT(r.param("scene/brightness"), WithinAbs(1.9, 1e-5));
    CHECK_THAT(r.param("scene/volumeDensity"), WithinAbs(0.3, 1e-5));
    CHECK(task->outcome().success);
    CHECK_FALSE(task->hold());
    // One iteration, one undo, across the hold.
    REQUIRE(r.edits.history().undoSize() == 1);
    CHECK(r.edits.history().undoLabel() == "denser and brighter");
    const auto users = r.rig.userMessages();
    REQUIRE(users.size() == 2);
    CHECK(users[1].find("A show was running") != std::string::npos);
    CHECK(users[1].find("parameter.set") != std::string::npos);
    REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine));
    CHECK_THAT(r.param("scene/brightness"), WithinAbs(brightBefore, 1e-5));
}

TEST_CASE("Stop works from a show hold: keep what was done, or undo it", "[integration][ai][claude][u4]") {
    Rig r("showstop");
    const double before = r.param("orb/scale");
    r.rig.script({
        fake::Turn{"Bigger.", {setParam("c1", "orb/scale", 4.0)}},
        fake::Turn{"More.", {setParam("c2", "orb/scale", 5.0)}, "", json{{"delayMs", 1500}}},
        fake::Turn{"Held."},
    });
    auto task = r.plane.submit("bigger");
    REQUIRE(r.waitFor([&] { return r.param("orb/scale") > 3.5; }));
    r.show = true;
    REQUIRE(r.runUntil(task, ai::TaskState::Held));
    REQUIRE(r.parked(task));
    SECTION("keep") {
        REQUIRE(r.plane.stopCurrentTask(true));
        CHECK(task->state() == ai::TaskState::Completed);
        CHECK_THAT(r.param("orb/scale"), WithinAbs(4.0, 1e-5));
        CHECK(r.edits.history().undoSize() == 1);
    }
    SECTION("undo, through cancel") {
        r.plane.cancelCurrentTask();
        CHECK(task->state() == ai::TaskState::Cancelled);
        CHECK(task->outcome().rolledBack);
        CHECK_THAT(r.param("orb/scale"), WithinAbs(before, 1e-5));
        CHECK(r.edits.history().undoSize() == 0);
    }
    CHECK_FALSE(task->hold());
}

TEST_CASE("Stop while the model's turn is still running under a show hold keeps or undoes, too",
          "[integration][ai][claude][u4]") {
    Rig r("showmid");
    const double before = r.param("orb/scale");
    r.rig.script({
        fake::Turn{"Bigger.", {setParam("c1", "orb/scale", 4.0)}},
        fake::Turn{"Thinking for a long time.", {setParam("c2", "orb/scale", 5.0)}, "", json{{"delayMs", 20000}}},
    });
    auto task = r.plane.submit("bigger");
    REQUIRE(r.waitFor([&] { return r.param("orb/scale") > 3.5; }));
    r.show = true;
    REQUIRE(r.runUntil(task, ai::TaskState::Held));
    CHECK(r.plane.runner().transactionOpen());
    SECTION("keep") {
        REQUIRE(r.plane.stopCurrentTask(true));
        REQUIRE(r.waitFor([&] { return task->finished(); }));
        CHECK(task->state() == ai::TaskState::Completed);
        CHECK(task->outcome().success);
        CHECK_THAT(r.param("orb/scale"), WithinAbs(4.0, 1e-5));
        CHECK(r.edits.history().undoSize() == 1);
    }
    SECTION("undo") {
        r.plane.cancelCurrentTask();
        REQUIRE(r.waitFor([&] { return task->finished(); }));
        CHECK(task->state() == ai::TaskState::Cancelled);
        CHECK_THAT(r.param("orb/scale"), WithinAbs(before, 1e-5));
        CHECK(r.edits.history().undoSize() == 0);
    }
}

TEST_CASE("A clean run is never held, and session.info says no hold",
          "[integration][ai][claude][u4]") {
    Rig r("noshow");
    r.rig.script({fake::Turn{"Bigger.", {setParam("c1", "orb/scale", 4.0)}}, fake::Turn{"Done."}});
    auto task = r.plane.submit("bigger");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    CHECK_FALSE(task->hold());
    CHECK(r.plane.runner().heldSeconds() == 0.0);
    CHECK(r.closed().empty());
    // No task: session.info's assistant block is the finished task's, never held.
    const api::CallResult info = r.plane.session().call("session.info", json::object());
    REQUIRE(info.success);
    CHECK(info.result.at("assistant").at("held") == false);
}

TEST_CASE("Unsaved work is the person's to settle: the call waits for save, discard or cancel",
          "[integration][ai][claude][u4]") {
    Rig r("dirty");
    r.plane.setAgentMayChangeProject(true);
    r.setup("project.create", json{{"path", "a/"}, {"scene", "empty"}});
    r.setup("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 1.5}});
    REQUIRE(r.engine.revisions().dirty());
    const fs::path file = r.engine.projectPath();
    const std::string onDisk = readText(file);
    r.rig.script({fake::Turn{"Closing it.", {fake::Call{"c1", "project.close", json::object()}}},
                  fake::Turn{"Dealt with."}});

    auto task = r.plane.submit("close the project");
    REQUIRE(r.runUntil(task, ai::TaskState::Held));
    auto hold = task->hold();
    REQUIRE(hold);
    CHECK(hold->reason == ai::TaskHold::Reason::Decision);
    const auto decision = r.plane.pendingDecision();
    REQUIRE(decision);
    CHECK(decision->kind == ai::DecisionKind::SaveDiscardCancel);
    CHECK(decision->tool == "project.close");
    CHECK(decision->defaultOption == "cancel");
    REQUIRE(decision->options.size() == 3);
    CHECK(decision->options[0].id == "save");
    CHECK(decision->options[1].id == "discard");
    CHECK(decision->options[1].destructive);
    CHECK(decision->options[2].id == "cancel");
    CHECK(decision->prompt.find("a.json") != std::string::npos);
    CHECK(decision->subject.at("revisions").at("project").is_number());
    // Held means held: nothing was discarded, the call has not answered, the project is as it was.
    CHECK(r.engine.projectPath() == file);
    CHECK(r.engine.revisions().dirty());
    CHECK(r.errorOf("c1").empty());

    // session.info carries the card's content.
    {
        const api::CallResult info = r.plane.session().call("session.info", json::object());
        REQUIRE(info.success);
        CHECK(info.result.at("assistant").at("decision").at("id") == decision->id);
        CHECK(info.result.at("assistant").at("decision").at("kind") == "save_discard_cancel");
    }

    // A write that arrives while it waits is refused at once, naming the decision; a read is not.
    {
        json reply;
        api::AttachCall write{"avgen", 1, "parameter.set", json{{"path", "orb/scale"}, {"value", 2.0}}, {}};
        r.plane.runner().hook()(write, [&](json j) { reply = std::move(j); });
        REQUIRE_FALSE(reply.is_null());
        CHECK(reply.at("error").at("code") == "BUSY");
        CHECK(reply.at("error").at("details").at("reason") == "decision");
        CHECK(reply.at("error").at("details").at("decision") == decision->id);
    }

    // A wrong id or an option it does not offer changes nothing.
    std::string why;
    CHECK_FALSE(r.plane.answerDecision("nope", "cancel", &why));
    CHECK_FALSE(r.plane.answerDecision(decision->id, "overwrite", &why));
    CHECK(why.find("does not offer") != std::string::npos);
    CHECK(task->state() == ai::TaskState::Held);

    SECTION("cancel: the call is refused as the person's no, the work is untouched, the task goes on") {
        REQUIRE(r.plane.answerDecision(decision->id, "cancel"));
        REQUIRE(r.runUntil(task, ai::TaskState::Completed));
        CHECK(r.engine.projectPath() == file);
        CHECK(r.engine.revisions().dirty());
        const json e = r.errorOf("c1");
        CHECK(e.value("code", "") == "PERMISSION_DENIED");
        CHECK(e.at("details").value("field", "") == "decision");
        CHECK(e.at("details").value("answer", "") == "cancel");
        const auto records = task->decisions();
        REQUIRE(records.size() == 1);
        CHECK(records[0].answer == "cancel");
        CHECK(records[0].answeredBy == "person");
        CHECK_FALSE(records[0].applied);
    }
    SECTION("discard: the project closes, unsaved changes gone") {
        REQUIRE(r.plane.answerDecision(decision->id, "discard"));
        REQUIRE(r.runUntil(task, ai::TaskState::Completed));
        CHECK(r.engine.projectPath().empty());
        CHECK(r.succeeded("c1"));
        CHECK(readText(file) == onDisk); // never written
        const auto records = task->decisions();
        REQUIRE(records.size() == 1);
        CHECK(records[0].answer == "discard");
        CHECK(records[0].applied);
    }
    SECTION("save: the project is saved, then closes") {
        REQUIRE(r.plane.answerDecision(decision->id, "save"));
        REQUIRE(r.runUntil(task, ai::TaskState::Completed));
        CHECK(r.engine.projectPath().empty());
        CHECK(r.succeeded("c1"));
        CHECK(readText(file) != onDisk); // the unsaved exposure is in the file now
        const auto records = task->decisions();
        REQUIRE(records.size() == 1);
        CHECK(records[0].answer == "save");
        CHECK(records[0].applied);
    }
    // The journal's sink saw it once, the held time is on the clock, and the activity stream has both ends.
    const auto sunk = r.closed();
    REQUIRE(sunk.size() == 1);
    CHECK(sunk[0].task == task->id());
    CHECK(sunk[0].toJson().at("decision").at("id") == decision->id);
    CHECK(r.plane.runner().heldSeconds() > 0.0);
    std::size_t raised = 0;
    std::size_t answered = 0;
    for (const ai::Activity& a : task->activities()) {
        if (a.kind == ai::ActivityKind::Decision) {
            (a.data.value("raised", false) ? raised : answered)++;
        }
    }
    CHECK(raised == 1);
    CHECK(answered == 1);
}

TEST_CASE("By default the assistant has no project lifecycle tools, so there is nothing to decide",
          "[integration][ai][claude][u4]") {
    Rig r("nolifecycle");
    r.rig.script({fake::Turn{"Closing it.", {fake::Call{"c1", "project.close", json::object()}}}, fake::Turn{"Done."}});
    auto task = r.plane.submit("close the project");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    CHECK(task->decisions().empty());
    CHECK(r.sawToolError("c1"));
    CHECK(r.rig.resultOf("c1").is_null()); // Claude Code never reached AV Gen: the tool was not offered
}

TEST_CASE("A file that exists is a yes or no: replace it, or leave it", "[integration][ai][claude][u4]") {
    Rig r("exists");
    r.plane.setAgentMayChangeProject(true);
    r.setup("project.create", json{{"path", "b/"}, {"scene", "empty"}});
    const fs::path file = r.engine.projectPath();
    r.setup("project.close", json::object());
    // `b` exists on disk: creating it again is the question.
    r.rig.script({fake::Turn{"Making b.", {fake::Call{"c1", "project.create", json{{"path", "b/"}, {"scene", "empty"}}}}},
                  fake::Turn{"Dealt with."}});
    auto task = r.plane.submit("make b");
    REQUIRE(r.runUntil(task, ai::TaskState::Held));
    const auto decision = r.plane.pendingDecision();
    REQUIRE(decision);
    CHECK(decision->kind == ai::DecisionKind::YesNo);
    CHECK(decision->defaultOption == "no");
    CHECK(decision->options[0].id == "yes");
    CHECK(decision->options[0].destructive); // replacing throws the old file away
    CHECK(decision->subject.at("path") == file.string());
    CHECK(r.engine.projectPath().empty());
    SECTION("no") {
        REQUIRE(r.plane.answerDecision(decision->id, "no"));
        REQUIRE(r.runUntil(task, ai::TaskState::Completed));
        CHECK(r.errorOf("c1").value("code", "") == "PERMISSION_DENIED");
        CHECK(r.engine.projectPath().empty());
    }
    SECTION("yes") {
        REQUIRE(r.plane.answerDecision(decision->id, "yes"));
        REQUIRE(r.runUntil(task, ai::TaskState::Completed));
        CHECK(r.succeeded("c1"));
        CHECK(r.engine.projectPath() == file);
        REQUIRE(task->decisions().size() == 1);
        CHECK(task->decisions()[0].applied);
    }
}

TEST_CASE("A destructive tool the transaction cannot undo is asked before it runs", "[integration][ai][claude][u4]") {
    Rig r("confirm");
    r.rig.script({fake::Turn{"Removing it.", {fake::Call{"c1", "test.discard_work", json::object()}}},
                  fake::Turn{"Dealt with."}});
    auto task = r.plane.submit("discard the work");
    REQUIRE(r.runUntil(task, ai::TaskState::Held));
    const auto decision = r.plane.pendingDecision();
    REQUIRE(decision);
    CHECK(decision->kind == ai::DecisionKind::YesNo);
    CHECK(decision->tool == "test.discard_work");
    CHECK(decision->defaultOption == "no");
    CHECK(r.errorOf("c1").empty()); // it has not run
    SECTION("no") {
        REQUIRE(r.plane.answerDecision(decision->id, "no"));
        REQUIRE(r.runUntil(task, ai::TaskState::Completed));
        const json e = r.errorOf("c1");
        CHECK(e.value("code", "") == "PERMISSION_DENIED");
        CHECK(e.at("details").value("field", "") == "decision");
    }
    SECTION("yes: the tool runs and answers as it always does") {
        REQUIRE(r.plane.answerDecision(decision->id, "yes"));
        REQUIRE(r.runUntil(task, ai::TaskState::Completed));
        CHECK(r.errorOf("c1").empty()); // it ran
    }
}

TEST_CASE("Stop works while a decision is open: nothing is applied, and the decision is recorded as stopped",
          "[integration][ai][claude][u4]") {
    Rig r("decisionstop");
    r.plane.setAgentMayChangeProject(true);
    r.setup("project.create", json{{"path", "a/"}, {"scene", "empty"}});
    r.setup("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 1.5}});
    const fs::path file = r.engine.projectPath();
    r.rig.script({fake::Turn{"Closing it.", {fake::Call{"c1", "project.close", json::object()}}}, fake::Turn{"Done."}});
    auto task = r.plane.submit("close the project");
    REQUIRE(r.runUntil(task, ai::TaskState::Held));
    REQUIRE(r.plane.pendingDecision());
    r.plane.cancelCurrentTask();
    REQUIRE(r.waitFor([&] { return task->finished(); }));
    CHECK(task->state() == ai::TaskState::Cancelled);
    CHECK(r.engine.projectPath() == file);
    CHECK(r.engine.revisions().dirty());
    CHECK_FALSE(r.plane.pendingDecision());
    REQUIRE(task->decisions().size() == 1);
    CHECK(task->decisions()[0].answer == "stopped");
    CHECK(task->decisions()[0].answeredBy == "stop");
    CHECK_FALSE(task->decisions()[0].applied);
}

TEST_CASE("A show that opens while a decision waits does not let the answer write", "[integration][ai][claude][u4]") {
    Rig r("decisionshow");
    r.plane.setAgentMayChangeProject(true);
    r.setup("project.create", json{{"path", "a/"}, {"scene", "empty"}});
    r.setup("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 1.5}});
    const fs::path file = r.engine.projectPath();
    r.rig.script({fake::Turn{"Closing it.", {fake::Call{"c1", "project.close", json::object()}}}, fake::Turn{"Held."}});
    auto task = r.plane.submit("close the project");
    REQUIRE(r.runUntil(task, ai::TaskState::Held));
    const auto decision = r.plane.pendingDecision();
    REQUIRE(decision);
    r.show = true;
    r.waitFor([] { return false; }, 0.2);
    // Still the decision's card, not replaced by the show's.
    REQUIRE(task->hold());
    CHECK(task->hold()->reason == ai::TaskHold::Reason::Decision);
    REQUIRE(r.plane.answerDecision(decision->id, "discard"));
    REQUIRE(r.parked(task));
    // The discard was not applied: the audience is watching.
    CHECK(r.engine.projectPath() == file);
    CHECK(r.engine.revisions().dirty());
    CHECK(r.errorOf("c1").at("details").value("reason", "") == "show");
    REQUIRE(task->decisions().size() == 1);
    CHECK_FALSE(task->decisions()[0].applied);
    CHECK(task->decisions()[0].note.find("show") != std::string::npos);
    CHECK(task->state() == ai::TaskState::Held);
    r.plane.cancelCurrentTask();
    CHECK(task->state() == ai::TaskState::Cancelled);
}
