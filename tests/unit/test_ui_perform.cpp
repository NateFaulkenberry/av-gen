// ADR-2407 (Studio UI overhaul, Phase F): the Perform workspace's logic, at CPU level (no ImGui, no GPU).
//
//   F-1  the Perform controller: the host's performance mode and the store's mirror move together; only the person's
//        session may set it (the assistant's cannot, however it asks)
//   F-2  the Go-live gate: every branch of the sheet (saved, agent task, gesture, renders, view, a show already active)
//   F-5  the monitor: the frame graph's classification, the rung and its choice, dropped frames, MIDI/OSC/audio, latency
//   F-7  the performer controls: ranges and mapping, direct writes that are never undone

#include "api/session.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/live_mode.hpp"
#include "params/parameter.hpp"
#include "ui/frame_graph.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/studio/go_live_gate.hpp"
#include "ui/studio/perform_monitor.hpp"
#include "ui/studio/performer_controls.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <map>
#include <memory>

using namespace avgen;
using Catch::Approx;
namespace st = avgen::ui::studio;
namespace us = avgen::ui::session;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

fs::path helixScene() { return fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json"; }

// ---- F-1 ----

ai::Tool performanceProbe(api::LocalHost& host) {
    ai::Tool t;
    t.definition.name = std::string(api::kPerformanceModeSetter);
    t.definition.title = "set performance mode";
    t.definition.description = "test probe";
    t.definition.inputSchema = ai::schema::object(json::object());
    t.definition.annotations.mutatesSession = true;
    t.execute = [&host](const json&, ai::ToolContext&) {
        host.setPerformanceMode(true);
        return ai::ToolResult::ok(json{{"on", true}}, "on");
    };
    return t;
}

// ---- F-2 ----

st::GoLiveFacts clean() {
    st::GoLiveFacts f;
    f.projectName = "Tide Garden";
    f.projectOpen = true;
    f.hasFile = true;
    f.writable = true;
    f.viewFull = true;
    return f;
}

// A copy, so the caller may pass the gate's temporary vector (`row(g.rows(), id)`).
using RowPtr = std::shared_ptr<const st::GoLiveRow>;
RowPtr row(const std::vector<st::GoLiveRow>& rows, st::GoLiveRowId id) {
    for (const auto& r : rows) {
        if (r.id == id) {
            return std::make_shared<const st::GoLiveRow>(r);
        }
    }
    return nullptr;
}

bool offers(const RowPtr& r, st::GoLiveAction a) {
    return r != nullptr && std::find(r->actions.begin(), r->actions.end(), a) != r->actions.end();
}

st::GoLiveGate prompting(const st::GoLiveFacts& f) {
    st::GoLiveGate g;
    g.begin(f);
    REQUIRE(g.state() == st::GoLiveState::Prompting);
    return g;
}

// Walks a gate that may confirm straight through to Done.
void goLive(st::GoLiveGate& g) {
    const auto view = g.choose(st::GoLiveAction::Confirm);
    REQUIRE(view.kind == st::GoLiveStep::Kind::SetViewFull);
    const auto enter = g.viewSet(true);
    REQUIRE(enter.kind == st::GoLiveStep::Kind::EnterPerformance);
    g.entered();
    REQUIRE(g.state() == st::GoLiveState::Done);
}

// ---- F-5 ----

st::MonitorInputs frameIn(double intervalMs, double budgetMs = 1000.0 / 60.0) {
    st::MonitorInputs in;
    in.frameIntervalMs = intervalMs;
    in.frameBudgetMs = budgetMs;
    in.gpuFrameMs = intervalMs * 0.7;
    in.cpuFrameMs = intervalMs * 0.3;
    return in;
}

// ---- F-7 ----

struct FakePort final : st::PerformerPort {
    std::map<st::PerformerControl, double> values;
    std::vector<std::pair<st::PerformerControl, double>> writes;
    std::vector<st::PerformerControl> resets;
    std::optional<double> read(st::PerformerControl id) const override {
        const auto it = values.find(id);
        return it == values.end() ? std::nullopt : std::optional<double>(it->second);
    }
    bool write(st::PerformerControl id, double v) override {
        writes.emplace_back(id, v);
        const bool changed = values[id] != v;
        values[id] = v;
        return changed;
    }
    void reset(st::PerformerControl id) override { resets.push_back(id); }
};

} // namespace

// ==== F-1 ================================================================================================================

TEST_CASE("The Perform controller moves the host's performance mode and the store's mirror together",
          "[ui][perform][f1][adr2407]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    st::StudioStore store;
    app::PerformController perform(host, store);
    CHECK_FALSE(perform.active());
    CHECK_FALSE(store.show.performanceMode);

    const auto v0 = store.version();
    CHECK(perform.enter());
    CHECK(host.performanceMode());
    CHECK(store.show.performanceMode);
    CHECK(store.version() > v0); // a reader watching the store's version sees it
    CHECK(host.showState().active);
    REQUIRE(host.showState().reasons.size() == 1);
    CHECK(host.showState().reasons[0] == api::ShowReason::Performance);

    const auto v1 = store.version();
    CHECK(perform.enter()); // idempotent
    CHECK(store.version() == v1);

    perform.leave();
    CHECK_FALSE(host.performanceMode());
    CHECK_FALSE(store.show.performanceMode);
    CHECK_FALSE(host.showState().active);
}

TEST_CASE("Leaving Perform leaves the show an open output is holding", "[ui][perform][f1][adr2407]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    api::ShowFacts facts;
    facts.outputsOpen = 1;
    host.setShowState([&facts] { return api::showStateFor(facts); });
    st::StudioStore store;
    app::PerformController perform(host, store);
    perform.enter();
    CHECK(host.showState().reasons.size() == 2);
    perform.leave();
    CHECK(host.showState().active); // RF5: "SHOW · output" stays
    REQUIRE(host.showState().reasons.size() == 1);
    CHECK(host.showState().reasons[0] == api::ShowReason::Output);
    CHECK_FALSE(store.show.performanceMode);
}

TEST_CASE("The store follows the host: a change made behind the controller's back is mirrored on sync",
          "[ui][perform][f1][adr2407]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    st::StudioStore store;
    app::PerformController perform(host, store);
    CHECK_FALSE(perform.sync());
    host.setPerformanceMode(true);
    CHECK(perform.sync());
    CHECK(store.show.performanceMode);
    CHECK_FALSE(perform.sync()); // nothing moved
    host.setPerformanceMode(false);
    CHECK(perform.sync());
    CHECK_FALSE(store.show.performanceMode);
}

// Leaving a show stops playback and returns the playhead to the start, as the transport's Stop does, by every way out;
// going in does not start or stop it.
TEST_CASE("Leaving Perform stops the transport at the start, whichever way the mode went off",
          "[ui][perform][f1][leave-stops]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    api::LocalHost host(engine);
    st::StudioStore store;
    app::PerformController perform(host, store);
    const auto playing = [&] { return engine.transport().snapshot().playing(); };
    const auto at = [&] { return engine.transport().snapshot().positionSeconds; };
    const auto playFrom = [&](double seconds) {
        engine.seekSeconds(seconds);
        engine.play();
        REQUIRE(playing());
    };

    engine.seekSeconds(2.0);
    REQUIRE(perform.enter());
    CHECK_FALSE(playing()); // going in starts nothing
    CHECK(at() == Approx(2.0));
    perform.leave(); // paused already: still back to the start
    CHECK_FALSE(playing());
    CHECK(at() == Approx(0.0));

    playFrom(2.0);
    REQUIRE(perform.enter());
    CHECK(playing()); // and stops nothing
    CHECK(at() == Approx(2.0));
    const bool dirty = engine.revisions().dirty();
    perform.leave(); // Leave Perform and the held chord
    CHECK_FALSE(playing());
    CHECK(at() == Approx(0.0));
    CHECK(engine.revisions().dirty() == dirty);

    playFrom(2.0);
    REQUIRE(perform.enter());
    host.setPerformanceMode(false); // the host turned the mode off
    CHECK(perform.sync());
    CHECK_FALSE(playing());
    CHECK(at() == Approx(0.0));

    playFrom(2.0);
    REQUIRE(perform.enter());
    CHECK(perform.request(api::ClientKind::Studio, false));
    CHECK_FALSE(playing());
    CHECK(at() == Approx(0.0));

    playFrom(2.0); // no show has been on since: a later frame leaves the transport alone
    CHECK_FALSE(perform.sync());
    CHECK(playing());
    CHECK(at() == Approx(2.0));
}

TEST_CASE("The assistant's session cannot set performance mode, and neither can a request from any other client",
          "[ui][perform][f1][adr2407][adr2320]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    api::LocalHost host(engine);
    st::StudioStore store;
    app::PerformController perform(host, store);

    for (const api::ClientKind kind : {api::ClientKind::StudioAgent, api::ClientKind::Mcp, api::ClientKind::JsonRpc,
                                       api::ClientKind::Cli, api::ClientKind::Test}) {
        INFO(api::clientKindName(kind));
        // The setter ADR-2176 proposes, as a probe: the session refuses it by kind before its body runs.
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "k", "1"};
        o.extraTools.push_back(performanceProbe(host));
        auto s = api::Session::create(std::move(o), host);
        REQUIRE(s.has_value());
        (*s)->pump();
        const api::CallResult r = (*s)->call(api::kPerformanceModeSetter);
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::PermissionDenied);
        perform.sync();
        CHECK_FALSE(host.performanceMode());
        CHECK_FALSE(store.show.performanceMode);
        // And the controller's own entry refuses the same kinds.
        CHECK_FALSE(perform.request(kind, true));
        CHECK_FALSE(perform.active());
        CHECK_FALSE(store.show.performanceMode);
    }

    // The person's session may: through the probe (the host flag, mirrored on the next sync) and through the controller.
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Studio, "studio", "1"};
    o.extraTools.push_back(performanceProbe(host));
    auto s = api::Session::create(std::move(o), host);
    REQUIRE(s.has_value());
    (*s)->pump();
    REQUIRE((*s)->call(api::kPerformanceModeSetter).success);
    CHECK(perform.sync());
    CHECK(store.show.performanceMode);
    CHECK(perform.request(api::ClientKind::Studio, false));
    CHECK_FALSE(host.performanceMode());
    CHECK_FALSE(store.show.performanceMode);
}

// ==== F-2 ================================================================================================================

TEST_CASE("Go live: no project refuses, performance already on ends at once", "[ui][perform][f2][adr2407]") {
    st::GoLiveGate g;
    auto f = clean();
    f.projectOpen = false;
    g.begin(f);
    CHECK(g.state() == st::GoLiveState::Refused);
    CHECK_FALSE(g.refusal().empty());
    CHECK(g.finished());

    f = clean();
    f.performanceMode = true;
    f.showActive = true;
    g.begin(f);
    CHECK(g.state() == st::GoLiveState::Done);
    CHECK(g.alreadyLive());

    CHECK(g.choose(st::GoLiveAction::Confirm).none()); // nothing to do once it has finished
    CHECK(g.rows().empty());
}

TEST_CASE("Go live: a clean project goes straight through, view first, performance mode last",
          "[ui][perform][f2][adr2407]") {
    auto g = prompting(clean());
    const auto rows = g.rows();
    CHECK(row(rows, st::GoLiveRowId::Saved)->state == st::GoLiveRowState::Ok);
    CHECK(row(rows, st::GoLiveRowId::Agent)->state == st::GoLiveRowState::Ok);
    CHECK(row(rows, st::GoLiveRowId::Gesture)->state == st::GoLiveRowState::Ok);
    CHECK(row(rows, st::GoLiveRowId::Renders) == nullptr);
    CHECK(row(rows, st::GoLiveRowId::View) == nullptr);
    CHECK(row(rows, st::GoLiveRowId::Show) == nullptr);
    CHECK(g.canConfirm());

    const auto view = g.choose(st::GoLiveAction::Confirm);
    REQUIRE(view.kind == st::GoLiveStep::Kind::SetViewFull);
    REQUIRE(view.tool.has_value());
    CHECK(view.tool->name == us::tool::view_set_mode.name);
    CHECK(view.arguments == json{{"mode", "full"}});
    CHECK(g.state() == st::GoLiveState::SwitchingView);
    CHECK(g.busy());
    CHECK(g.choose(st::GoLiveAction::Confirm).none()); // not twice
    const auto enter = g.viewSet(true);
    CHECK(enter.kind == st::GoLiveStep::Kind::EnterPerformance);
    CHECK(g.state() == st::GoLiveState::Entering);
    g.entered();
    CHECK(g.state() == st::GoLiveState::Done);
    CHECK_FALSE(g.alreadyLive());
}

TEST_CASE("Go live: if Full cannot be set, entry is refused and performance mode is never asked for",
          "[ui][perform][f2][adr2407]") {
    auto f = clean();
    f.viewFull = false;
    auto g = prompting(f);
    CHECK(row(g.rows(), st::GoLiveRowId::View)->state == st::GoLiveRowState::Info);
    REQUIRE(g.choose(st::GoLiveAction::Confirm).kind == st::GoLiveStep::Kind::SetViewFull);
    const auto next = g.viewSet(false, "no viewport");
    CHECK(next.none());
    CHECK(g.state() == st::GoLiveState::Refused);
    CHECK(g.refusal().find("no viewport") != std::string::npos);
    g.entered(); // a stray report changes nothing
    CHECK(g.state() == st::GoLiveState::Refused);
}

TEST_CASE("Go live: unsaved changes block until saved or accepted", "[ui][perform][f2][adr2407]") {
    auto f = clean();
    f.dirty = true;
    {
        auto g = prompting(f);
        const auto saved = row(g.rows(), st::GoLiveRowId::Saved);
        CHECK(saved->state == st::GoLiveRowState::Blocker);
        CHECK(offers(saved, st::GoLiveAction::SaveAndGoLive));
        CHECK(offers(saved, st::GoLiveAction::GoLiveUnsaved));
        CHECK_FALSE(g.canConfirm());
        CHECK(g.choose(st::GoLiveAction::Confirm).none()); // refused: stays on the sheet
        CHECK(g.state() == st::GoLiveState::Prompting);

        CHECK(g.choose(st::GoLiveAction::GoLiveUnsaved).none());
        CHECK(row(g.rows(), st::GoLiveRowId::Saved)->state == st::GoLiveRowState::Warning);
        CHECK(g.canConfirm());
        goLive(g);
    }
    {
        auto g = prompting(f);
        const auto save = g.choose(st::GoLiveAction::SaveAndGoLive);
        REQUIRE(save.kind == st::GoLiveStep::Kind::Save);
        CHECK(save.tool->name == us::tool::project_save.name);
        CHECK(g.state() == st::GoLiveState::Saving);
        CHECK(g.busy());
        CHECK(g.choose(st::GoLiveAction::GoLiveUnsaved).none()); // not while a save is in flight
        // The save failed: the sheet is back, still blocking, and says why.
        CHECK(g.saveFinished(false, "disk full").none());
        CHECK(g.state() == st::GoLiveState::Prompting);
        const auto saved = row(g.rows(), st::GoLiveRowId::Saved);
        CHECK(saved->state == st::GoLiveRowState::Blocker);
        CHECK(saved->under.find("disk full") != std::string::npos);
        // Try again: it works. The poll may still read dirty for a tick; the gate does not ask again.
        REQUIRE(g.choose(st::GoLiveAction::SaveAndGoLive).kind == st::GoLiveStep::Kind::Save);
        g.saveFinished(true);
        g.update(f); // the stale facts
        CHECK(row(g.rows(), st::GoLiveRowId::Saved)->state == st::GoLiveRowState::Ok);
        goLive(g);
    }
}

TEST_CASE("Go live: a project with no file or a read-only folder offers what it can", "[ui][perform][f2][adr2407]") {
    auto f = clean();
    f.hasFile = false;
    {
        auto g = prompting(f);
        const auto saved = row(g.rows(), st::GoLiveRowId::Saved);
        CHECK(saved->state == st::GoLiveRowState::Blocker); // never saved counts as unsaved
        CHECK(offers(saved, st::GoLiveAction::SaveAndGoLive));
    }
    f = clean();
    f.dirty = true;
    f.writable = false;
    {
        auto g = prompting(f);
        const auto saved = row(g.rows(), st::GoLiveRowId::Saved);
        CHECK_FALSE(offers(saved, st::GoLiveAction::SaveAndGoLive)); // it cannot be saved here
        CHECK(offers(saved, st::GoLiveAction::GoLiveUnsaved));
        CHECK(g.choose(st::GoLiveAction::SaveAndGoLive).none()); // an action not offered is ignored
        CHECK(g.state() == st::GoLiveState::Prompting);
    }
}

TEST_CASE("Go live: an agent task that holds the writer offers Wait, Stop and keep, Stop and undo",
          "[ui][perform][f2][adr2407]") {
    auto f = clean();
    f.agentHoldsWriter = true;
    f.agentLabel = "add fog to the bridge";
    {
        auto g = prompting(f);
        const auto agent = row(g.rows(), st::GoLiveRowId::Agent);
        CHECK(agent->state == st::GoLiveRowState::Blocker);
        CHECK(agent->under.find("add fog to the bridge") != std::string::npos);
        CHECK(offers(agent, st::GoLiveAction::Wait));
        CHECK(offers(agent, st::GoLiveAction::StopKeep));
        CHECK(offers(agent, st::GoLiveAction::StopUndo));
        CHECK(g.choose(st::GoLiveAction::Confirm).none());
        CHECK(g.state() == st::GoLiveState::Prompting);
    }
    // Stop and keep: the step, the in-flight state, then the control plane's projection clears the blocker.
    {
        auto g = prompting(f);
        const auto stop = g.choose(st::GoLiveAction::StopKeep);
        REQUIRE(stop.kind == st::GoLiveStep::Kind::StopTask);
        CHECK(stop.keepChanges);
        CHECK(g.state() == st::GoLiveState::StoppingTask);
        CHECK(g.busy());
        CHECK(row(g.rows(), st::GoLiveRowId::Agent)->state == st::GoLiveRowState::Blocker);
        CHECK(g.taskStopped(true).none());
        CHECK(g.state() == st::GoLiveState::Prompting);
        CHECK_FALSE(g.canConfirm()); // the projection still says it works: nothing is assumed
        g.update(clean());
        CHECK(g.canConfirm());
        goLive(g);
    }
    {
        auto g = prompting(f);
        const auto stop = g.choose(st::GoLiveAction::StopUndo);
        REQUIRE(stop.kind == st::GoLiveStep::Kind::StopTask);
        CHECK_FALSE(stop.keepChanges);
        g.taskStopped(true);
        g.update(clean());
        goLive(g);
    }
    // A stop that failed keeps the sheet up, with the reason, and offers the choices again.
    {
        auto g = prompting(f);
        REQUIRE(g.choose(st::GoLiveAction::StopKeep).kind == st::GoLiveStep::Kind::StopTask);
        g.taskStopped(false, "Claude Code did not exit");
        const auto agent = row(g.rows(), st::GoLiveRowId::Agent);
        CHECK(agent->state == st::GoLiveRowState::Blocker);
        CHECK(agent->under.find("Claude Code did not exit") != std::string::npos);
        CHECK(offers(agent, st::GoLiveAction::StopKeep));
    }
}

TEST_CASE("Go live: a stop that was accepted shows as stopping until the task has ended, and never goes live by itself",
          "[ui][perform][f2][golive]") {
    for (const auto action : {st::GoLiveAction::StopKeep, st::GoLiveAction::StopUndo}) {
        auto f = clean();
        f.agentHoldsWriter = true;
        f.agentLabel = "paint the hill";
        auto g = prompting(f);
        REQUIRE(g.choose(action).kind == st::GoLiveStep::Kind::StopTask);
        CHECK(g.taskStopped(true).none());
        CHECK(g.update(f).none()); // still undoing
        const auto agent = row(g.rows(), st::GoLiveRowId::Agent);
        CHECK(agent->state == st::GoLiveRowState::Blocker);
        CHECK(agent->text == "Stopping Claude");
        CHECK(agent->actions.empty());
        CHECK_FALSE(g.canConfirm());
        CHECK(g.update(clean()).none()); // it ended: the person still presses Go live
        CHECK(g.state() == st::GoLiveState::Prompting);
        CHECK(g.canConfirm());
    }
}

TEST_CASE("Go live: Wait proceeds by itself when the task ends, and Cancel abandons the wait",
          "[ui][perform][f2][adr2407]") {
    auto f = clean();
    f.agentHoldsWriter = true;
    f.agentLabel = "paint the hill";
    {
        auto g = prompting(f);
        CHECK(g.choose(st::GoLiveAction::Wait).none());
        CHECK(g.waiting());
        const auto agent = row(g.rows(), st::GoLiveRowId::Agent);
        CHECK(agent->text.find("Waiting") != std::string::npos);
        CHECK(agent->actions.empty());
        CHECK(g.update(f).none()); // still working
        const auto step = g.update(clean()); // it finished
        CHECK(step.kind == st::GoLiveStep::Kind::SetViewFull);
        CHECK_FALSE(g.waiting());
        CHECK(g.viewSet(true).kind == st::GoLiveStep::Kind::EnterPerformance);
    }
    {
        // Waiting does not skip another blocker: a gesture that is open still holds it.
        auto g = prompting(f);
        g.choose(st::GoLiveAction::Wait);
        auto g2 = clean();
        g2.gestureOpen = true;
        CHECK(g.update(g2).none());
        CHECK(g.waiting());
        CHECK(g.update(clean()).kind == st::GoLiveStep::Kind::SetViewFull);
    }
    {
        auto g = prompting(f);
        g.choose(st::GoLiveAction::Wait);
        CHECK(g.choose(st::GoLiveAction::Cancel).none());
        CHECK(g.state() == st::GoLiveState::Cancelled);
        CHECK_FALSE(g.waiting());
        CHECK(g.update(clean()).none()); // a cancelled sheet does not start anything
    }
}

TEST_CASE("Go live: a plan waiting for the person does not hold the writer", "[ui][perform][f2][adr2407]") {
    auto f = clean();
    f.agentDeciding = true;
    f.agentLabel = "rework the sky";
    auto g = prompting(f);
    const auto agent = row(g.rows(), st::GoLiveRowId::Agent);
    CHECK(agent->state == st::GoLiveRowState::Info);
    CHECK(agent->actions.empty());
    CHECK(g.canConfirm());
}

TEST_CASE("Go live: an open edit gesture blocks and offers nothing but time", "[ui][perform][f2][adr2407]") {
    auto f = clean();
    f.gestureOpen = true;
    f.gestureLabel = "Move light";
    auto g = prompting(f);
    const auto gesture = row(g.rows(), st::GoLiveRowId::Gesture);
    CHECK(gesture->state == st::GoLiveRowState::Blocker);
    CHECK(gesture->actions.empty());
    CHECK(gesture->under.find("Move light") != std::string::npos);
    CHECK(g.choose(st::GoLiveAction::Confirm).none());
    g.update(clean()); // the gesture ended
    CHECK(g.canConfirm());
}

TEST_CASE("Go live: a project with a song asks what to react to and never blocks on it", "[ui][perform][f2][adr3444]") {
    auto g = prompting(clean());
    CHECK_FALSE(row(g.rows(), st::GoLiveRowId::React));
    CHECK_FALSE(g.reactsToInput().has_value());

    auto f = clean();
    f.songAnswer = false;
    g = prompting(f);
    const auto rows = g.rows();
    const auto react = row(rows, st::GoLiveRowId::React);
    REQUIRE(react);
    CHECK(react->text == "This project has a song. React to");
    CHECK(react->actions == std::vector<st::GoLiveAction>{st::GoLiveAction::ReactSong, st::GoLiveAction::ReactInput});
    CHECK(g.reactsToInput() == std::optional<bool>(false));
    CHECK(g.canConfirm());
    CHECK(g.choose(st::GoLiveAction::ReactInput).none());
    g.update(f); // the facts are read again every frame: the person's press stays
    CHECK(g.reactsToInput() == std::optional<bool>(true));
}

TEST_CASE("Go live: renders only inform, and say how many", "[ui][perform][f2][adr2407]") {
    auto f = clean();
    f.rendersRunning = 1;
    {
        auto g = prompting(f);
        const auto r = row(g.rows(), st::GoLiveRowId::Renders);
        REQUIRE(r != nullptr);
        CHECK(r->state == st::GoLiveRowState::Info);
        CHECK(r->text == "1 render will pause");
        CHECK(r->under == "It carries on after the show");
        CHECK(g.canConfirm());
    }
    f.rendersRunning = 2;
    auto g = prompting(f);
    CHECK(row(g.rows(), st::GoLiveRowId::Renders)->text == "2 renders will pause");
    CHECK(g.canConfirm());
}

TEST_CASE("Go live: a show that is already active warns, and Stop and undo warns the audience may see a stall",
          "[ui][perform][f2][adr2407]") {
    auto f = clean();
    f.showActive = true;
    f.showReasons = {"output"};
    f.agentHoldsWriter = true;
    f.agentLabel = "x";
    auto g = prompting(f);
    const auto show = row(g.rows(), st::GoLiveRowId::Show);
    REQUIRE(show != nullptr);
    CHECK(show->state == st::GoLiveRowState::Warning);
    CHECK(show->under.find("stall") != std::string::npos);
    CHECK(g.undoMayStallAudience());

    // A show with no audience-facing reason (only performance, which cannot be: the gate ends at once) does not warn
    // of a stall.
    f.showReasons = {"transport"};
    auto h = prompting(f);
    CHECK_FALSE(h.undoMayStallAudience());
    CHECK(row(h.rows(), st::GoLiveRowId::Show)->under == "The song is playing");
}

TEST_CASE("Go live: something that appears while the view switches brings the sheet back", "[ui][perform][f2][adr2407]") {
    auto g = prompting(clean());
    REQUIRE(g.choose(st::GoLiveAction::Confirm).kind == st::GoLiveStep::Kind::SetViewFull);
    auto f = clean();
    f.gestureOpen = true; // the person grabbed a gizmo while the call was in flight
    CHECK(g.update(f).none());
    CHECK(g.state() == st::GoLiveState::SwitchingView);
    CHECK(g.viewSet(true).none());
    CHECK(g.state() == st::GoLiveState::Prompting);
    CHECK_FALSE(g.canConfirm());
    g.update(clean());
    goLive(g);
}

TEST_CASE("Go live: performance mode turned on elsewhere while the sheet is up ends it as already live",
          "[ui][perform][f2][adr2407]") {
    auto g = prompting(clean());
    auto f = clean();
    f.performanceMode = true;
    g.update(f);
    CHECK(g.state() == st::GoLiveState::Done);
    CHECK(g.alreadyLive());
    auto h = prompting(clean());
    auto closed = clean();
    closed.projectOpen = false;
    h.update(closed);
    CHECK(h.state() == st::GoLiveState::Refused);
}

TEST_CASE("Go live: Cancel from the sheet, and nothing is cancelled mid-step", "[ui][perform][f2][adr2407]") {
    auto g = prompting(clean());
    CHECK(g.choose(st::GoLiveAction::Cancel).none());
    CHECK(g.state() == st::GoLiveState::Cancelled);
    CHECK(g.finished());

    auto h = prompting(clean());
    REQUIRE(h.choose(st::GoLiveAction::Confirm).kind == st::GoLiveStep::Kind::SetViewFull);
    CHECK(h.choose(st::GoLiveAction::Cancel).none());
    CHECK(h.state() == st::GoLiveState::SwitchingView); // the view call is in flight: it finishes first
    // A gate can be begun again after it ended.
    h.viewSet(false, "x");
    h.begin(clean());
    CHECK(h.state() == st::GoLiveState::Prompting);
    CHECK(h.refusal().empty());
}

TEST_CASE("Go live: the facts come from the store", "[ui][perform][f2][adr2407]") {
    st::StudioStore store;
    us::SessionInfoView info;
    info.project.state = "open";
    info.project.file = "/projects/Tide Garden/Tide Garden.json";
    info.project.writable = true;
    info.revisions = {5, 1, 3, true};
    info.show.active = true;
    info.show.reasons = {"output"};
    store.applyInfo(info);
    store.setView(st::ViewChoice::Draft);

    st::AgentTask t;
    t.id = "t1";
    t.label = "add fog";
    t.phase = st::AgentTask::Phase::Held;
    store.setAgentTasks({t});

    us::TransactionView tx;
    tx.state = "open";
    tx.label = "Move light";
    store.session.transaction = tx;

    us::JobEntry render;
    render.job.tool = "render.start";
    render.job.state = api::JobState::Running;
    us::JobEntry done = render;
    done.job.state = api::JobState::Succeeded;
    us::JobEntry other;
    other.job.tool = "stems.analyze";
    other.job.state = api::JobState::Running;
    store.jobs.jobs = {render, done, other};

    const auto f = st::GoLiveFacts::from(store);
    CHECK(f.projectOpen);
    CHECK(f.projectName == "Tide Garden");
    CHECK(f.hasFile);
    CHECK(f.writable);
    CHECK(f.dirty);
    CHECK(f.agentHoldsWriter);
    CHECK(f.agentLabel == "add fog");
    CHECK(f.gestureOpen);
    CHECK(f.gestureLabel == "Move light");
    CHECK(f.rendersRunning == 1); // the finished render and the non-render job do not count
    CHECK_FALSE(f.viewFull);
    CHECK(f.showActive);
    CHECK(f.showReasons == std::vector<std::string>{"output"});
    CHECK_FALSE(f.performanceMode);

    // A plan waiting is Deciding, not a writer.
    t.phase = st::AgentTask::Phase::Deciding;
    store.setAgentTasks({t});
    const auto d = st::GoLiveFacts::from(store);
    CHECK_FALSE(d.agentHoldsWriter);
    CHECK(d.agentDeciding);
}

// ==== F-5 ================================================================================================================

TEST_CASE("The frame ring classifies late frames and spikes", "[ui][perform][f5][adr2407]") {
    ui::FrameRing ring;
    const double budget = 16.0;
    for (int i = 0; i < 20; ++i) {
        ring.push(10.0, 8.0, 2.0);
    }
    // Late is a frame the audience saw: one and a half times the budget or more, when the screen shows the frame before it
    // again. This test counted every frame over the budget line until 1 Jan 2027, so a show that ran at a steady 60 had
    // "late" frames at 16.9 ms of 16.7.
    ring.push(24.0, 8.0, 2.0); // 1.5x the budget: late
    ring.push(23.9, 8.0, 2.0); // over the budget, on time: a spike beside a median of 10
    ring.push(16.9, 8.0, 2.0); // a little over the budget: 1.69x the median, a spike too
    ring.push(15.5, 8.0, 2.0); // 1.5x the median of 10, inside the budget: a spike
    ring.push(14.0, 8.0, 2.0); // 1.4x: not a spike
    const auto g = ring.graph(ui::FrameSeries::Frame, 30.0, budget);
    CHECK(g.xs.size() == 25);
    CHECK(g.median == Approx(10.0));
    CHECK(g.missY == std::vector<double>{24.0});
    CHECK(g.spikeY == std::vector<double>{23.9, 16.9, 15.5});
    CHECK(g.peak == Approx(24.0));
    CHECK(g.xs.back() == Approx(0.0)); // x is seconds before now
    CHECK(g.xs.front() < 0.0);

    // The window: only the last second.
    const auto recent = ring.graph(ui::FrameSeries::Frame, 0.05, budget);
    CHECK(recent.xs.size() < g.xs.size());
    CHECK(recent.xs.size() >= 3);

    // A sample with no timing (negative) is skipped, not plotted as zero.
    ui::FrameRing noGpu;
    noGpu.push(10.0, -1.0, 2.0);
    noGpu.push(10.0, 8.0, 2.0);
    CHECK(noGpu.graph(ui::FrameSeries::Gpu, 10.0, budget).xs.size() == 1);
    CHECK(noGpu.graph(ui::FrameSeries::Cpu, 10.0, budget).xs.size() == 2);
}

TEST_CASE("The frame ring is bounded and keeps the newest", "[ui][perform][f5][adr2407]") {
    ui::FrameRing ring(8);
    for (int i = 1; i <= 20; ++i) {
        ring.push(static_cast<double>(i), 1.0, 1.0);
    }
    CHECK(ring.size() == 8);
    const auto g = ring.graph(ui::FrameSeries::Frame, 1000.0, 100.0);
    REQUIRE(g.ys.size() == 8);
    CHECK(g.ys.front() == 13.0); // oldest first
    CHECK(g.ys.back() == 20.0);
    ring.clear();
    CHECK(ring.size() == 0);
    CHECK(ring.clock() == 0.0);
}

TEST_CASE("The rung choice is Auto, then the five levels, and round-trips", "[ui][perform][f5][adr2407]") {
    CHECK(std::string(st::rungChoiceLabel(0)) == "Auto");
    CHECK(std::string(st::rungChoiceLabel(1)) == "Ultra");
    CHECK(std::string(st::rungChoiceLabel(5)) == "Emergency");
    CHECK(std::string(st::rungChoiceLabel(99)) == "Auto");
    CHECK(st::rungChoiceIndex(std::nullopt) == 0);
    CHECK_FALSE(st::rungFromChoice(0).has_value());
    CHECK_FALSE(st::rungFromChoice(99).has_value());
    for (std::size_t i = 1; i < st::kRungChoices; ++i) {
        const auto level = st::rungFromChoice(i);
        REQUIRE(level.has_value());
        CHECK(st::rungChoiceIndex(level) == i);
        CHECK(std::string(app::liveQualityLevelName(*level)) == st::rungChoiceLabel(i)); // the legacy names
    }
}

TEST_CASE("The monitor says how even the pictures are, which dropped frames do not", "[ui][perform][adr3364]") {
    st::PerformMonitor m;
    m.beginShow(0, 0.0);
    auto in = frameIn(33.3);
    in.rung.paced = true;
    m.update(in, 0.1);
    CHECK(m.view().even.under == "even: not timed yet");
    CHECK(m.view().even.tone == st::Tone::Off);
    in.pictures.handover.covered = true;
    m.update(in, 0.2);
    CHECK(m.view().even.under == "even: window covered"); // fits its box at the smallest window
    CHECK(m.view().evenWhy == "the window is covered or hidden, so its pictures are not shown");
    CHECK(m.view().even.tone == st::Tone::Warn);
    in.pictures.handover.covered = false;
    CHECK(m.view().unevenText.empty());

    in.pictures.measured = true;
    in.pictures.recent = {300, 40, 38, 2, 83.4, 10.0};
    in.pictures.total = {3000, 400, 380, 9, 254.0, 100.0};
    m.beginShow(0, 1.0); // the count so far was before the show
    m.update(in, 1.1);
    CHECK(m.view().unevenText == "Held 0, short 0, missed 0");
    in.pictures.total = {3300, 440, 418, 11, 254.0, 110.0};
    m.update(in, 11.1);
    auto v = m.view();
    CHECK(v.drops == st::MonitorNumber{"0", st::Tone::Good, "dropped this show", {}, st::Tone::Off});
    CHECK(v.even.value == "74%");
    CHECK(v.even.tone == st::Tone::Warn);
    CHECK(v.unevenText == "Held 40, short 38, missed 2");

    // The projection opened: its own counts, from the start.
    in.pictures.recent = {30, 0, 0, 0, 33.4, 1.0};
    in.pictures.total = {30, 0, 0, 0, 33.4, 1.0};
    m.update(in, 12.1);
    v = m.view();
    CHECK(v.even.tone == st::Tone::Good);
    CHECK(v.unevenText == "Held 0, short 0, missed 0");
}

TEST_CASE("Headroom is the tighter margin, shows a negative value, and is green only when real",
          "[ui][perform][f5][adr2407]") {
    st::PerformMonitor m;
    m.beginShow(0, 0.0);
    auto in = frameIn(16.7);
    in.rung.available = true;
    in.rung.level = "High";
    in.rung.automatic = true;
    in.rung.budgetMs = 14.7;
    in.rung.gpuMs = 15.4;                      // over the GPU budget
    in.medianFrameMs = 1000.0 / 60.0;          // a display-capped frame: the frame margin reads exactly zero
    m.update(in, 0.1);
    auto v = m.view();
    REQUIRE(v.headroomMs.has_value());
    CHECK(*v.headroomMs == Approx(-0.7).margin(1e-9));
    CHECK(v.frame.more == "over by 0.7 ms");
    CHECK(v.frame.moreTone == st::Tone::Warn);

    // Inside the GPU budget but with no real margin: neither green nor an alarm.
    in.rung.gpuMs = 14.6;
    m.update(in, 0.2);
    v = m.view();
    CHECK(v.frame.moreTone == st::Tone::Normal);
    CHECK(v.frame.more == "0.0 ms spare"); // the frame margin is the tighter one

    // A real margin is green.
    in.rung.gpuMs = 10.0;
    in.medianFrameMs = 13.0;
    m.update(in, 0.3);
    v = m.view();
    CHECK(v.frame.moreTone == st::Tone::Good);
    CHECK(v.frame.more == "3.7 ms spare");

    // Paced: the GPU span is never a margin (ADR-1362); only the frame's counts.
    in.rung.paced = true;
    in.rung.gpuMs = 99.0;
    m.update(in, 0.4);
    CHECK(m.view().frame.moreTone == st::Tone::Good);

    // No GPU timing, no median: nothing to say.
    st::PerformMonitor fresh;
    auto none = frameIn(0.0);
    none.gpuFrameMs = -1.0;
    none.medianFrameMs = -1.0;
    fresh.update(none, 0.0);
    CHECK(fresh.view().frame.more.empty());
}

TEST_CASE("The monitor reads the frame, the GPU against its budget, and the headroom", "[ui][perform][f5][adr2407]") {
    st::PerformMonitor m;
    m.beginShow(0, 0.0);
    auto in = frameIn(16.0);
    in.rung.available = true;
    in.rung.level = "High";
    in.rung.automatic = true;
    in.rung.budgetMs = 14.67;
    in.rung.gpuMs = 11.2;
    in.medianFrameMs = 14.0;
    m.update(in, 0.1);
    auto v = m.view();
    CHECK(v.frame.value == "62 fps");
    CHECK(v.frame.under == "16.0 ms a frame");
    CHECK(v.gpu.value == "11.2 ms");
    CHECK(v.gpu.under == "GPU, of 14.7 ms");
    CHECK(v.gpu.tone == st::Tone::Normal);
    REQUIRE(v.headroomMs.has_value());
    CHECK(*v.headroomMs == Approx(1000.0 / 60.0 - 14.0));
    CHECK(v.frame.more == "2.7 ms spare");
    CHECK(v.frame.moreTone == st::Tone::Good);

    // Over the GPU budget, not paced: flagged. Paced: shown but never flagged (the clock-scaled span, ADR-1362).
    in.rung.gpuMs = 16.0;
    in.medianFrameMs = 18.0;
    m.update(in, 0.2);
    v = m.view();
    CHECK(v.gpu.tone == st::Tone::Warn);
    CHECK(v.frame.moreTone == st::Tone::Warn);
    CHECK(v.frame.more == "over by 1.3 ms");
    in.rung.paced = true;
    m.update(in, 0.3);
    CHECK(m.view().gpu.tone == st::Tone::Normal);

    // No timing yet, no median yet.
    st::PerformMonitor fresh;
    auto none = frameIn(0.0);
    none.gpuFrameMs = -1.0;
    none.medianFrameMs = -1.0;
    fresh.update(none, 0.0);
    v = fresh.view();
    CHECK(v.frame.value == "--");
    CHECK(v.gpu.value == "--");
    CHECK(v.gpu.tone == st::Tone::Off);
    CHECK_FALSE(v.headroomMs.has_value());
    CHECK(v.frame.more.empty());
}

TEST_CASE("The monitor's rung says Auto or pinned, and says when it is stuck at the bottom", "[ui][perform][f5][adr2407]") {
    st::PerformMonitor m;
    auto in = frameIn(16.0);
    m.update(in, 0.0);
    CHECK(m.view().rung == "No level yet");

    in.rung.available = true;
    in.rung.level = "Medium";
    in.rung.automatic = true;
    m.update(in, 0.1);
    auto v = m.view();
    CHECK(v.rung == "Medium, auto");
    CHECK(v.rungChoice == 0);
    CHECK_FALSE(v.rungReadOnly);

    in.rung.automatic = false; // pinned
    m.update(in, 0.2);
    v = m.view();
    CHECK(v.rung == "Medium, pinned");
    CHECK(v.rungChoice == 3);
    CHECK(std::string(st::rungChoiceLabel(v.rungChoice)) == "Medium");

    in.rung.fromCommandLine = true;
    m.update(in, 0.3);
    CHECK(m.view().rungReadOnly);
    in.rung.fromCommandLine = false;

    in.rung.automatic = true;
    in.rung.level = "Emergency";
    in.rung.atBottom = true;
    in.rung.paced = true;
    in.rung.recentMisses = 4;
    m.update(in, 0.4);
    v = m.view();
    CHECK(v.rungTone == st::Tone::Warn);
    CHECK(v.rungNote.find("lowest") != std::string::npos);

    in.rung.atBottom = false;
    in.rung.recentMisses = 0;
    in.rung.lastDrop = "3 missed frames; shadows grew";
    m.update(in, 0.5);
    CHECK(m.view().rungNote == "Last drop: 3 missed frames; shadows grew");
    CHECK(m.view().rungTone == st::Tone::Normal);
}

TEST_CASE("Dropped frames count from the show's start, by the controller's misses when paced, by the budget otherwise",
          "[ui][perform][f5][adr2407]") {
    st::PerformMonitor m;
    m.beginShow(100, 0.0); // the controller already missed 100 before the show
    auto in = frameIn(16.0);
    in.rung.paced = true;
    in.controllerMissedDeadlines = 100;
    m.update(in, 0.1);
    CHECK(m.dropped() == 0);
    CHECK(m.view().drops.value == "0");
    CHECK(m.view().drops.tone == st::Tone::Good);
    in.controllerMissedDeadlines = 103;
    m.update(in, 0.2);
    CHECK(m.dropped() == 3);
    CHECK(m.view().drops.value == "3");
    CHECK(m.view().drops.tone == st::Tone::Warn);
    // The controller was reset by a new scene: never a negative count.
    in.controllerMissedDeadlines = 2;
    m.update(in, 0.3);
    CHECK(m.dropped() == 0);

    // Not paced: frames over the frame budget since the start.
    st::PerformMonitor u;
    u.beginShow(0, 0.0);
    u.update(frameIn(10.0), 0.0);
    u.update(frameIn(25.0), 0.1);
    u.update(frameIn(40.0), 0.2);
    CHECK(u.dropped() == 2);
    u.beginShow(0, 1.0); // a new show starts again at zero, with an empty history
    CHECK(u.dropped() == 0);
    CHECK(u.view().graph.xs.empty());
}

TEST_CASE("The monitor shows MIDI, OSC and audio-in activity and how long since", "[ui][perform][f5][adr2407]") {
    st::PerformMonitor m;
    m.beginShow(0, 0.0);
    auto in = frameIn(16.0);
    // Everything closed.
    m.update(in, 0.0);
    auto v = m.view();
    CHECK(v.midi == st::MonitorLine{st::Tone::Off, "MIDI closed"});
    CHECK(v.osc == st::MonitorLine{st::Tone::Off, "OSC closed"});
    CHECK(v.audio == st::MonitorLine{st::Tone::Off, "Audio in closed"});
    CHECK(v.latency == "Latency --");

    // Open, nothing received yet.
    in.live.midiOpen = true;
    in.live.midiSource = "nanoKONTROL2";
    in.live.midiSources = 1;
    in.live.oscOpen = true;
    in.live.oscPort = 9000;
    in.live.audioOpen = true;
    in.live.audioDevice = "BlackHole 16ch";
    in.live.audioReceiving = true;
    in.live.audioLevelDb = -18.4f;
    in.live.midiToFrameMs = 4.0;
    in.live.snapshotToFrameMs = 23.0;
    m.update(in, 1.0);
    v = m.view();
    CHECK(v.midi.text == "MIDI nanoKONTROL2, nothing yet");
    CHECK(v.osc.text == "OSC :9000, nothing yet");
    CHECK(v.audio.text == "Audio in BlackHole 16ch, -18 dBFS");
    CHECK(v.audio.tone == st::Tone::Good);
    CHECK(v.latency == "Latency 23 ms audio, 4 ms MIDI");
    CHECK(v.analysis.empty()); // no analysed frames yet
    in.live.timbreMicros = 118.4;
    in.live.audioFrames = 5400;
    m.update(in, 1.0);
    CHECK(m.view().analysis == "Analysis 118 us a frame, 5400 frames");

    // OSC arrives at t=2; read at t=2.2: "last 0.2 s", active tone. At t=5 it has gone quiet.
    in.live.oscMessages = 7;
    in.live.midiMessages = 40;
    in.live.midiReceiving = true;
    m.update(in, 2.0);
    m.update(in, 2.2);
    v = m.view();
    CHECK(v.osc.text == "OSC :9000, last 0.2 s");
    CHECK(v.osc.tone == st::Tone::Good);
    CHECK(v.midi.text == "MIDI nanoKONTROL2, last 0.2 s");
    CHECK(v.midi.tone == st::Tone::Good);
    in.live.midiReceiving = false;
    m.update(in, 5.0);
    v = m.view();
    CHECK(v.osc.text == "OSC :9000, last 3.0 s");
    CHECK(v.osc.tone == st::Tone::Normal);
    CHECK(v.midi.tone == st::Tone::Normal);

    // Device trouble: MIDI open with no device, audio with no signal, audio with dropped snapshots.
    in.live.midiSources = 0;
    m.update(in, 5.1);
    CHECK(m.view().midi == st::MonitorLine{st::Tone::Warn, "MIDI: no device"});
    in.live.audioReceiving = false;
    m.update(in, 5.2);
    CHECK(m.view().audio.text == "Audio in BlackHole 16ch, no signal");
    CHECK(m.view().audio.tone == st::Tone::Warn);
    in.live.audioReceiving = true;
    in.live.audioDropped = 3;
    m.update(in, 5.3);
    CHECK(m.view().audio.text == "Audio in BlackHole 16ch, -18 dBFS, 3 dropped");
    CHECK(m.view().audio.tone == st::Tone::Warn);

    // MIDI alone: the latency line falls back to it; "*" is all inputs.
    in.live.audioOpen = false;
    in.live.midiSources = 2;
    in.live.midiSource = "*";
    m.update(in, 5.4);
    v = m.view();
    CHECK(v.latency == "Latency 4 ms");
    CHECK(v.midi.text.starts_with("MIDI all inputs"));
    // ADR-3444: a show of a song project that reacts to its song says so beside the MIDI it hears.
    in.live.liveInputOff = true;
    m.update(in, 5.5);
    CHECK(m.view().midi.text.find("(reacting to the song)") != std::string::npos);
}

TEST_CASE("The monitor's graph is the shared ring's, windowed and classified against the frame budget",
          "[ui][perform][f5][adr2407]") {
    st::PerformMonitor m;
    m.beginShow(0, 0.0);
    for (int i = 0; i < 30; ++i) {
        m.update(frameIn(10.0), i * 0.01);
    }
    m.update(frameIn(30.0), 0.5);
    const auto v = m.view(ui::FrameSeries::Frame, 5.0);
    CHECK(v.graph.xs.size() == 31);
    CHECK(v.graph.missY == std::vector<double>{30.0});
    CHECK(v.frameBudgetMs == Approx(1000.0 / 60.0));
    const auto gpu = m.view(ui::FrameSeries::Gpu, 5.0);
    CHECK(gpu.series == ui::FrameSeries::Gpu);
    CHECK(gpu.graph.ys.front() == Approx(7.0));
}

// ==== F-7 ================================================================================================================

TEST_CASE("The performer controls' ranges are the legacy Live panel's", "[ui][perform][f7][adr2407]") {
    using C = st::PerformerControl;
    const auto& gain = st::performerSpec(C::Gain);
    CHECK(std::string(gain.path) == "audio/inputGain");
    CHECK(gain.lo == -24.0);
    CHECK(gain.hi == 18.0);
    CHECK(std::string(st::performerSpec(C::Sensitivity).path) == "sonic/response/sensitivity");
    for (const C c : {C::Attack, C::Release, C::Smoothing}) {
        CHECK(st::performerSpec(c).lo == 0.25);
        CHECK(st::performerSpec(c).hi == 4.0);
        CHECK(st::performerSpec(c).scale == st::PerformerScale::Log);
    }
    CHECK(std::string(st::performerSpec(C::Attack).path) == "sonic/response/attack");
    CHECK(std::string(st::performerSpec(C::Release).path) == "sonic/response/release");
    CHECK(std::string(st::performerSpec(C::Smoothing).path).empty());
    CHECK(std::string(st::kNotUndoneLabel) == "live input: not undone");
    for (std::size_t i = 0; i < st::kPerformerControls; ++i) {
        CHECK(static_cast<std::size_t>(st::performerControlAt(i)) == i);
    }
}

TEST_CASE("The performer controls carry Transients, Sustain and a reset (the Live panel's Response block)",
          "[ui][perform][g5][adr2464]") {
    using C = st::PerformerControl;
    CHECK(st::kPerformerControls == 7);
    CHECK(std::string(st::performerSpec(C::Transients).path) == "sonic/response/transient");
    CHECK(std::string(st::performerSpec(C::Sustain).path) == "sonic/response/sustain");
    for (const C c : {C::Transients, C::Sustain}) {
        CHECK(st::performerSpec(c).lo == 0.0);
        CHECK(st::performerSpec(c).hi == 1.0);
        CHECK(st::performerSpec(c).def == 0.5);
    }
    FakePort port;
    for (std::size_t i = 0; i < st::kPerformerControls; ++i) {
        port.values[st::performerControlAt(i)] = 0.9;
    }
    st::PerformerControls controls(port);
    CHECK(controls.set(C::Transients, 0.2));
    CHECK(controls.set(C::Sustain, 0.0));
    CHECK(port.values[C::Transients] == Approx(0.2));
    controls.resetAll(); // the panel's Reset all
    CHECK(port.resets.size() == st::kPerformerControls); // all seven, one call each
    for (const C c : {C::Transients, C::Sustain, C::Sensitivity, C::Gain}) {
        CHECK(std::count(port.resets.begin(), port.resets.end(), c) == 1);
    }
}

TEST_CASE("The performer controls map a slider to a value and back, clamped", "[ui][perform][f7][adr2407]") {
    using C = st::PerformerControl;
    for (std::size_t i = 0; i < st::kPerformerControls; ++i) {
        const auto& spec = st::performerSpec(st::performerControlAt(i));
        CHECK(st::performerFromNormalized(spec, 0.0) == Approx(spec.lo));
        CHECK(st::performerFromNormalized(spec, 1.0) == Approx(spec.hi));
        CHECK(st::performerNormalized(spec, spec.lo) == Approx(0.0).margin(1e-12));
        CHECK(st::performerNormalized(spec, spec.hi) == Approx(1.0));
        for (const double t : {0.1, 0.37, 0.5, 0.9}) {
            CHECK(st::performerNormalized(spec, st::performerFromNormalized(spec, t)) == Approx(t));
        }
        CHECK(st::performerClamp(spec, spec.hi * 10.0 + 100.0) == spec.hi);
        CHECK(st::performerClamp(spec, spec.lo - 100.0) == spec.lo);
        CHECK(st::performerFromNormalized(spec, 5.0) == Approx(spec.hi));
        CHECK(st::performerFromNormalized(spec, -5.0) == Approx(spec.lo));
    }
    // A log control's middle is the geometric mean: 1x for 0.25..4.
    CHECK(st::performerFromNormalized(st::performerSpec(C::Attack), 0.5) == Approx(1.0));
    CHECK(st::performerClamp(st::performerSpec(C::Gain), std::nan("")) == st::performerSpec(C::Gain).def);
    CHECK(st::performerText(st::performerSpec(C::Gain), 2.0) == "+2.0 dB");
    CHECK(st::performerText(st::performerSpec(C::Gain), -6.04) == "-6.0 dB");
    CHECK(st::performerText(st::performerSpec(C::Sensitivity), 0.5) == "0.50");
    CHECK(st::performerText(st::performerSpec(C::Release), 1.0) == "1.00x");
    CHECK(st::gainDbToLinear(0.0) == Approx(1.0));
    CHECK(st::gainDbToLinear(20.0) == Approx(8.0)); // capped at the parameter's ceiling
    CHECK(st::gainLinearToDb(1.0) == Approx(0.0).margin(1e-9));
    CHECK(st::gainLinearToDb(0.0) == Approx(-80.0)); // the floor
}

TEST_CASE("The performer controls write directly, clamped, and only what the project has", "[ui][perform][f7][adr2407]") {
    using C = st::PerformerControl;
    FakePort port;
    port.values[C::Gain] = 0.0;
    port.values[C::Smoothing] = 1.0; // a project with no sonic block: no response controls
    st::PerformerControls controls(port);

    const auto state = controls.read();
    REQUIRE(state.size() == st::kPerformerControls);
    CHECK(state[0].available);
    CHECK(state[0].text == "+0.0 dB");
    CHECK_FALSE(state[1].available); // sensitivity
    CHECK_FALSE(state[2].available); // attack
    CHECK_FALSE(state[3].available); // release
    CHECK(state[4].available);
    CHECK(state[4].normalized == Approx(0.5));

    CHECK(controls.set(C::Gain, 99.0)); // clamped to +18 dB
    CHECK(port.writes.back() == std::make_pair(C::Gain, 18.0));
    CHECK_FALSE(controls.set(C::Gain, 18.0)); // no change
    CHECK_FALSE(controls.set(C::Sensitivity, 0.7)); // not in this project: nothing written
    for (const auto& w : port.writes) {
        CHECK(w.first != C::Sensitivity);
    }
    CHECK(controls.setNormalized(C::Smoothing, 1.0));
    CHECK(port.writes.back() == std::make_pair(C::Smoothing, 4.0));
    CHECK(controls.writes() == 2);

    port.values[C::Sensitivity] = 0.3;
    controls.resetAll();
    CHECK(port.resets.size() == 3); // gain, sensitivity, smoothing: only those the project has
}

TEST_CASE("The engine's performer port writes the parameters directly and never into the edit history",
          "[ui][perform][f7][adr2407]") {
    using C = st::PerformerControl;
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    app::EditSystem edits;
    edits.attach(&engine);
    // The response controls exist while a project has a sonic block; the same descriptors, added by hand.
    auto& params = engine.params();
    const auto add = [&params](const char* path, float def, float lo, float hi) {
        if (params.find(path) == nullptr) {
            params.add(params::ParamDesc<float>{.path = path, .defaultValue = def, .hardMin = lo, .hardMax = hi,
                                                .softMin = lo, .softMax = hi});
        }
    };
    add("sonic/response/sensitivity", 0.5f, 0.0f, 1.0f);
    add("sonic/response/attack", 1.0f, 0.25f, 4.0f);
    add("sonic/response/release", 1.0f, 0.25f, 4.0f);
    REQUIRE(params.find("audio/inputGain") != nullptr);

    std::vector<float> told;
    st::EnginePerformerPort port(engine, [&told](float v) { told.push_back(v); });
    st::PerformerControls controls(port);
    const auto revision = engine.revisions().project;

    // Gain rides in dB over a linear parameter.
    CHECK(controls.set(C::Gain, 6.0));
    CHECK(params.find("audio/inputGain")->baseComponent(0) == Approx(std::pow(10.0f, 6.0f / 20.0f)).epsilon(1e-4));
    CHECK(*port.read(C::Gain) == Approx(6.0).epsilon(1e-3));
    CHECK(controls.set(C::Sensitivity, 0.8));
    CHECK(params.find("sonic/response/sensitivity")->baseComponent(0) == Approx(0.8f));
    CHECK(controls.set(C::Attack, 2.0));
    CHECK(controls.set(C::Release, 0.5));
    CHECK(params.find("sonic/response/attack")->baseComponent(0) == Approx(2.0f));
    CHECK(params.find("sonic/response/release")->baseComponent(0) == Approx(0.5f));
    CHECK(controls.set(C::Smoothing, 2.0));
    CHECK(engine.liveSonicSmoothing() == Approx(2.0f));
    REQUIRE(told.size() == 1);
    CHECK(told[0] == Approx(2.0f));

    // Direct: the project's revision moved (the title's dot, as for the legacy sliders), the history did not.
    CHECK(engine.revisions().project > revision);
    CHECK_FALSE(edits.history().canUndo());

    // Reset puts the project's own values back (gain: 0 dB; the response controls: their defaults; smoothing: 1x).
    controls.resetAll();
    CHECK(*port.read(C::Gain) == Approx(0.0).margin(1e-4));
    CHECK(params.find("sonic/response/sensitivity")->baseComponent(0) == Approx(0.5f));
    CHECK(params.find("sonic/response/attack")->baseComponent(0) == Approx(1.0f));
    CHECK(engine.liveSonicSmoothing() == Approx(1.0f));
    CHECK_FALSE(edits.history().canUndo());
}
