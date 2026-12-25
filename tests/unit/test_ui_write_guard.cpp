// Phase C1: the one-writer guard's decisions and the status bar's job and agent feed, at logic level (no ImGui, no GPU).
//
// The guard stands in for the engine's write lease (U-1): while an agent task can change the project the person's own
// edits are refused, and reading, navigating, selecting and scrubbing never are. These tests pin which edit source is
// refused in which task phase (idle, working, paused, held, deciding, stopped), that the Session client refuses a
// mutating tool and nothing else, and what the status bar says and where a click on it goes.

#include "api/session.hpp"
#include "app/engine.hpp"
#include "ui/session/job_feed.hpp"
#include "ui/session/session_client.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/shell/status_logic.hpp"
#include "ui/studio/write_guard.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <chrono>

using namespace avgen;
using Catch::Matchers::WithinAbs;
using nlohmann::json;
namespace st = avgen::ui::studio;
namespace sh = avgen::ui::shell;
namespace us = avgen::ui::session;
namespace tool = avgen::ui::session::tool;

namespace {

st::AgentTask task(st::AgentTask::Phase phase, bool finished = false, std::string step = {}) {
    st::AgentTask t;
    t.id = "t1";
    t.label = "#1 brighter fog";
    t.state = "working";
    t.agent = "Assistant";
    t.phase = phase;
    t.finished = finished;
    t.step = std::move(step);
    return t;
}

st::AgentsSlice agentsWith(st::AgentTask t) {
    st::AgentsSlice a;
    a.tasks.push_back(std::move(t));
    return a;
}

const std::vector<st::EditSource> kWrites = {st::EditSource::Slider,      st::EditSource::InspectorField,
                                             st::EditSource::Gizmo,       st::EditSource::UndoRedo,
                                             st::EditSource::EditCommand, st::EditSource::Timeline,
                                             st::EditSource::SessionCall};
const std::vector<st::EditSource> kFree = {st::EditSource::Read,  st::EditSource::Navigate, st::EditSource::Select,
                                           st::EditSource::Scrub, st::EditSource::View,     st::EditSource::Save,
                                           st::EditSource::Stop};

} // namespace

TEST_CASE("Every edit source is classified, and the two lists are the whole enum", "[ui][writer]") {
    for (const st::EditSource s : kWrites) {
        INFO(st::editSourceName(s));
        CHECK(st::isWrite(s));
    }
    for (const st::EditSource s : kFree) {
        INFO(st::editSourceName(s));
        CHECK_FALSE(st::isWrite(s));
    }
    CHECK(kWrites.size() + kFree.size() == static_cast<std::size_t>(st::EditSource::Stop) + 1);
}

TEST_CASE("Idle: no source is refused", "[ui][writer]") {
    const st::AgentsSlice none;
    for (const st::EditSource s : kWrites) {
        CHECK(st::decide(s, none).allowed);
    }
    CHECK(st::writerRefusal(none).empty());
}

TEST_CASE("Working: every writing source is refused with the reason; reading, selecting and scrubbing are not",
          "[ui][writer]") {
    const st::AgentsSlice working = agentsWith(task(st::AgentTask::Phase::Working));
    for (const st::EditSource s : kWrites) {
        INFO(st::editSourceName(s));
        const st::GuardDecision d = st::decide(s, working);
        CHECK_FALSE(d.allowed);
        CHECK_FALSE(static_cast<bool>(d));
        CHECK(d.reason == "Claude is working. Press Stop in Create to edit.");
    }
    for (const st::EditSource s : kFree) {
        INFO(st::editSourceName(s));
        const st::GuardDecision d = st::decide(s, working);
        CHECK(d.allowed);
        CHECK(d.reason.empty());
    }
}

TEST_CASE("Paused and held keep the writer (their transaction is open); a plan waiting for a decision does not",
          "[ui][writer]") {
    const st::AgentsSlice paused = agentsWith(task(st::AgentTask::Phase::Paused));
    const st::AgentsSlice held = agentsWith(task(st::AgentTask::Phase::Held));
    const st::AgentsSlice deciding = agentsWith(task(st::AgentTask::Phase::Deciding));
    for (const st::EditSource s : kWrites) {
        CHECK_FALSE(st::decide(s, paused).allowed);
        CHECK_FALSE(st::decide(s, held).allowed);
        CHECK(st::decide(s, deciding).allowed); // nothing has changed yet
    }
    CHECK(st::writerRefusal(paused).find("paused") != std::string::npos);
    CHECK(st::writerRefusal(held).find("waiting for you") != std::string::npos);
    CHECK(st::writerRefusal(deciding).empty());
}

TEST_CASE("Stopped, done or rolled back: the writer is released the moment the task is finished", "[ui][writer]") {
    st::AgentsSlice a = agentsWith(task(st::AgentTask::Phase::Working));
    CHECK_FALSE(st::decide(st::EditSource::Slider, a).allowed);
    a.tasks[0].finished = true; // Stop finished rolling it back (the projection sets this, never the state's words)
    a.tasks[0].state = "rolled back";
    for (const st::EditSource s : kWrites) {
        CHECK(st::decide(s, a).allowed);
    }
    CHECK(a.writer() == nullptr);
}

TEST_CASE("A task whose projection says nothing keeps the guard on (the safe side)", "[ui][writer]") {
    st::AgentTask t;
    t.id = "x";
    t.label = "something";
    t.state = "some state this build does not know";
    CHECK(t.phase == st::AgentTask::Phase::Working);
    CHECK_FALSE(st::decide(st::EditSource::Gizmo, agentsWith(t)).allowed);
}

TEST_CASE("The Session client refuses a mutating tool while the gate holds, and only that", "[ui][writer][session]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Studio, "writer-test", "1"};
    auto s = api::Session::create(std::move(o), host);
    REQUIRE(s.has_value());
    (*s)->pump();
    // The client carries a call to the next frame once a frame's calls have taken 2 ms. What is tested here is who may
    // write, so the clock stands still: on a busy machine the read below alone can take longer than that.
    us::SessionClient::Options options;
    options.now = [] { return std::chrono::steady_clock::time_point{}; };
    us::SessionClient client(**s, options);

    std::string reason;
    client.setWriteGate([&] { return reason; });
    const json args{{"path", "orb/scale"}, {"value", 1.7}};
    const auto baseOf = [&] { return engine.params().find("orb/scale")->baseComponent(0); };
    const float before = baseOf();

    reason = "Claude is working. Press Stop in Create to edit.";
    bool called = false;
    us::CallSpec spec;
    spec.onDone = [&](const api::CallResult&) { called = true; };
    const us::CallHandle refused = client.call(tool::parameter_set, args, spec);
    REQUIRE(refused.done());
    CHECK(refused.route() == us::RouteTaken::Refused);
    CHECK_FALSE(refused.result().success);
    REQUIRE(refused.result().error.has_value());
    CHECK(refused.result().error->code == ai::ToolErrorCode::Busy);
    CHECK(refused.result().error->details["field"] == "writer");
    CHECK(called);
    CHECK(client.refusedWrites() == 1);
    CHECK_THAT(baseOf(), WithinAbs(before, 1e-6)); // it never reached the engine

    const us::CallHandle read = client.call(tool::project_get_state);
    CHECK(read.done());
    CHECK(read.result().success); // a read is not the gate's
    CHECK(client.refusedWrites() == 1);

    reason.clear(); // the task ended
    const us::CallHandle ok = client.call(tool::parameter_set, args);
    REQUIRE(ok.done());
    CHECK(ok.result().success);
    CHECK_THAT(baseOf(), WithinAbs(1.7, 1e-5));
}

// ---- the status bar's feed -------------------------------------------------------------------------------------------

TEST_CASE("The agent item says working, paused, held or deciding, with the current step", "[ui][feed]") {
    CHECK(sh::agentText({}).empty());
    CHECK(sh::agentTip({}).empty());

    st::AgentsSlice a = agentsWith(task(st::AgentTask::Phase::Working, false, "scene.set_parameter"));
    CHECK(sh::agentText(a) == "Claude working: scene.set_parameter");
    a.tasks[0].step.clear(); // no step yet: the request stands in
    CHECK(sh::agentText(a) == "Claude working: #1 brighter fog");
    a.tasks[0].phase = st::AgentTask::Phase::Paused;
    CHECK(sh::agentText(a) == "Claude paused");
    a.tasks[0].phase = st::AgentTask::Phase::Held;
    CHECK(sh::agentText(a) == "Claude held: #1 brighter fog");
    a.tasks[0].phase = st::AgentTask::Phase::Deciding;
    CHECK(sh::agentText(a) == "Claude: needs your decision");
    a.tasks[0].finished = true;
    CHECK(sh::agentText(a).empty()); // a finished task is never shown as active

    // Compact: a long step is cut, never wrapped.
    st::AgentsSlice longStep = agentsWith(task(st::AgentTask::Phase::Working, false, std::string(80, 's')));
    CHECK(sh::agentText(longStep).size() < 60);

    // The tip says what the lock means while the writer is held, and not when nothing has changed.
    CHECK(sh::agentTip(agentsWith(task(st::AgentTask::Phase::Working))).find("Stop it to edit") != std::string::npos);
    CHECK(sh::agentTip(agentsWith(task(st::AgentTask::Phase::Deciding))).find("Nothing has changed") !=
          std::string::npos);
}

namespace {
us::JobEntry job(us::JobOrigin origin, std::string source, std::string tool, api::JobState state, std::string phase,
                 double progress) {
    us::JobEntry e;
    e.origin = origin;
    e.source = std::move(source);
    e.job.tool = std::move(tool);
    e.job.state = state;
    e.job.phase = std::move(phase);
    e.job.progress = progress;
    return e;
}
} // namespace

TEST_CASE("The jobs item lists the running jobs with progress, finished ones left out, and counts the overflow",
          "[ui][feed]") {
    st::JobsSlice jobs;
    CHECK(sh::jobsTip(jobs).empty());
    jobs.jobs.push_back(job(us::JobOrigin::Assistant, "Assistant", "render.start", api::JobState::Running,
                            "rendering", 0.34));
    jobs.jobs.push_back(job(us::JobOrigin::Operator, "You", "render.start", api::JobState::Queued, "", 0.0));
    jobs.jobs.push_back(job(us::JobOrigin::Operator, "You", "render.start", api::JobState::Succeeded, "", 1.0));
    jobs.jobs.push_back(job(us::JobOrigin::Operator, "You", "render.start", api::JobState::Running,
                            "held: show active", 0.0));
    jobs.unfinished = 3;
    const std::string tip = sh::jobsTip(jobs);
    CHECK(tip.find("Assistant: render.start rendering 34%") != std::string::npos);
    CHECK(tip.find("You: render.start queued") != std::string::npos);
    CHECK(tip.find("You: render.start held: show active") != std::string::npos); // a state, never a failure
    CHECK(tip.find("100%") == std::string::npos);                                 // the finished job is not listed
    CHECK(tip.find("more") == std::string::npos);
    const std::string capped = sh::jobsTip(jobs, 2);
    CHECK(capped.find("+1 more") != std::string::npos);
}

TEST_CASE("A click opens the agent in Create and a job where its output lands", "[ui][feed]") {
    CHECK(sh::agentTarget().workspace == sh::WorkspaceId::Create);
    CHECK(sh::agentTarget().panel.empty());
    const sh::StatusTarget assistant =
        sh::jobTarget(job(us::JobOrigin::Assistant, "Assistant", "render.start", api::JobState::Running, "", 0.1));
    CHECK(assistant.workspace == sh::WorkspaceId::Create);
    for (const us::JobOrigin origin : {us::JobOrigin::Operator}) {
        const sh::StatusTarget t = sh::jobTarget(job(origin, "You", "render.start", api::JobState::Running, "", 0.1));
        CHECK(t.workspace == sh::WorkspaceId::Render);
        CHECK(t.panel.empty());
    }
}

TEST_CASE("Engine jobs flow from the tables through the feed and the store to the status text", "[ui][feed]") {
    auto assistantTable = std::make_shared<api::JobTable>();
    auto operatorTable = std::make_shared<api::JobTable>();
    us::JobFeed feed;
    feed.add(std::make_unique<us::JobTableSource>(us::JobOrigin::Assistant, "Assistant", assistantTable));
    feed.add(std::make_unique<us::JobTableSource>(us::JobOrigin::Operator, "You", operatorTable));
    st::StudioStore store;
    store.applyJobs(feed);
    CHECK(sh::jobsText(store.jobs).empty());

    const std::string a = assistantTable->create("render.start", "sequence", json::object(), "");
    const std::string b = operatorTable->create("studio.render", "sequence", json::object(), "");
    REQUIRE(feed.refresh(/*relistAll=*/true));
    store.applyJobs(feed);
    CHECK(store.jobs.unfinished == 2);
    CHECK(sh::jobsText(store.jobs) == "Jobs 2 \xc2\xb7 queued");

    assistantTable->update(a, [](api::JobRecord& r) {
        r.state = api::JobState::Running;
        r.phase = "rendering";
        r.progress = 0.34;
    });
    REQUIRE(feed.refresh());
    store.applyJobs(feed);
    CHECK(sh::jobsText(store.jobs) == "Jobs 2 \xc2\xb7 rendering 34%");
    REQUIRE(store.jobs.headline.has_value());
    CHECK(sh::jobTarget(*store.jobs.headline).workspace == sh::WorkspaceId::Create); // the assistant's render
    const std::string tip = sh::jobsTip(store.jobs);
    CHECK(tip.find("Assistant: render.start rendering 34%") != std::string::npos);
    CHECK(tip.find("studio.render queued") != std::string::npos);
    (void)b;
}
