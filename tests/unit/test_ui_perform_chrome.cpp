// ADR-2416 / ADR-2417 (Studio UI overhaul, Phase F, pieces F-3 and F-10): the logic behind Perform's chrome, at CPU
// level (no ImGui, no GPU).
//
//   F-3  Perform is left only by turning performance mode off, and lands where the person left from; a show's rides do
//        not mark the project unsaved, and the show's end lists what moved so one question can keep or put it back; the
//        leave chord must be held, and a tap does nothing
//   F-10 the assistant's one line, "held during the show", only for a task held because a show runs

#include "app/engine.hpp"
#include "params/parameter.hpp"
#include "ui/shell/workspaces.hpp"
#include "ui/studio/perform_rides.hpp"
#include "ui/studio/performer_controls.hpp"
#include "ui/studio/store.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <map>

using namespace avgen;
using Catch::Approx;
namespace st = avgen::ui::studio;
namespace us = avgen::ui::session;
namespace sh = avgen::ui::shell;
using C = st::PerformerControl;

namespace {

// A port over a map: the five controls, no engine.
class MapPort final : public st::PerformerPort {
public:
    std::map<C, double> values{{C::Gain, 0.0}, {C::Sensitivity, 0.5}, {C::Attack, 1.0}, {C::Release, 1.0},
                               {C::Smoothing, 1.0}};
    [[nodiscard]] std::optional<double> read(C id) const override {
        const auto it = values.find(id);
        return it == values.end() ? std::nullopt : std::optional<double>(it->second);
    }
    bool write(C id, double v) override {
        const bool changed = values[id] != v;
        values[id] = v;
        return changed;
    }
    void reset(C id) override { values[id] = st::performerSpec(id).def; }
};

st::StudioStore openStore() {
    st::StudioStore store;
    us::SessionInfoView info;
    info.project.state = "open";
    info.project.file = "/projects/Tide Garden/Tide Garden.json";
    info.project.writable = true;
    store.applyInfo(info);
    return store;
}

} // namespace

TEST_CASE("F-3: Perform is in the registry and needs a project", "[ui][perform][f3][adr2416]") {
    sh::WorkspaceContext none;
    CHECK_FALSE(sh::workspaceAvailability(sh::WorkspaceId::Perform, none).enabled);
    sh::WorkspaceContext open{.projectOpen = true};
    CHECK(sh::workspaceAvailability(sh::WorkspaceId::Perform, open).enabled);
}

TEST_CASE("F-3: while performance mode is on, no workspace change leaves Perform", "[ui][perform][f3][adr2416]") {
    st::StudioStore store = openStore();
    REQUIRE(store.setWorkspace(sh::WorkspaceId::Inspect));
    REQUIRE(store.setWorkspace(sh::WorkspaceId::Perform));
    REQUIRE(store.workspace.leftForPerform == sh::WorkspaceId::Inspect);
    store.setPerformanceMode(true);
    // A shortcut, the palette or a landing rule asking for another workspace is refused.
    CHECK_FALSE(store.setWorkspace(sh::WorkspaceId::Inspect));
    CHECK_FALSE(store.setWorkspace(sh::WorkspaceId::Home));
    CHECK(store.workspace.current == sh::WorkspaceId::Perform);
    // Performance mode off (Leave Perform): the person lands where they were.
    store.setPerformanceMode(false);
    sh::LandingContext ctx;
    ctx.event = sh::LandingEvent::ReturnedFromPerform;
    ctx.leftForPerform = store.workspace.leftForPerform;
    const sh::WorkspaceId target = sh::defaultLanding(ctx);
    CHECK(target == sh::WorkspaceId::Inspect);
    CHECK(store.setWorkspace(target));
    CHECK(store.workspace.current == sh::WorkspaceId::Inspect);
}

TEST_CASE("F-3: rides are remembered, listed when they moved, and can be put back", "[ui][perform][f3][adr2416]") {
    MapPort port;
    st::ShowRides rides;
    rides.begin(port);
    CHECK(rides.active());
    CHECK(rides.changes(port).empty());
    CHECK(st::rideQuestion(rides.changes(port)).asked() == false);

    port.write(C::Gain, 3.0);
    port.write(C::Release, 2.0);
    port.write(C::Smoothing, 2.5); // the machine's, never asked about
    const auto changes = rides.changes(port);
    REQUIRE(changes.size() == 2);
    CHECK(changes[0].id == C::Gain);
    CHECK(changes[0].before == Approx(0.0));
    CHECK(changes[0].after == Approx(3.0));
    CHECK(changes[1].id == C::Release);
    const st::RideQuestion q = st::rideQuestion(changes);
    REQUIRE(q.asked());
    CHECK(q.title == "Keep the values the show ended on?");
    CHECK(q.lines.size() == 2);
    CHECK(q.lines[0].find("Gain") != std::string::npos);

    rides.putBack(port);
    CHECK(rides.changes(port).empty());
    CHECK(*port.read(C::Gain) == Approx(0.0));
    CHECK(*port.read(C::Smoothing) == Approx(2.5)); // not the project's: left alone
    rides.end();
    CHECK_FALSE(rides.active());
}

TEST_CASE("F-3: a control the project does not have is not a ride", "[ui][perform][f3][adr2416]") {
    MapPort port;
    port.values.erase(C::Sensitivity);
    st::ShowRides rides;
    rides.begin(port);
    port.write(C::Sensitivity, 0.9); // appears mid-show (a project switch): there is no start value to compare
    CHECK(rides.changes(port).empty());
}

TEST_CASE("F-3: quiet rides change the value and mark nothing unsaved", "[ui][perform][f3][adr2416]") {
    app::Engine engine{app::EngineMode::Offline};
    REQUIRE(engine.loadFile(std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
    REQUIRE(engine.params().find("audio/inputGain") != nullptr);
    st::EnginePerformerPort port(engine);
    st::PerformerControls controls(port);
    const auto before = engine.revisions();

    port.quiet = true;
    CHECK(controls.set(C::Gain, 6.0));
    CHECK(*port.read(C::Gain) == Approx(6.0).epsilon(1e-3));
    CHECK(engine.revisions() == before); // not unsaved

    // The show's end: the person keeps the values, and the project is changed from then on.
    port.quiet = false;
    engine.noteAuthoredWriteWithoutUndo();
    CHECK(engine.revisions().project > before.project);
}

TEST_CASE("F-3: putting values back through the engine leaves the project as it was", "[ui][perform][f3][adr2416]") {
    app::Engine engine{app::EngineMode::Offline};
    REQUIRE(engine.loadFile(std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
    st::EnginePerformerPort port(engine);
    port.quiet = true;
    st::ShowRides rides;
    rides.begin(port);
    const auto before = engine.revisions();
    CHECK(port.write(C::Gain, 9.0));
    REQUIRE(rides.changes(port).size() == 1);
    rides.putBack(port);
    CHECK(rides.changes(port).empty());
    CHECK(engine.revisions() == before);
}

TEST_CASE("F-3: the leave chord must be held; a tap does nothing", "[ui][perform][f3][adr2416]") {
    st::HeldChord chord(1.0);
    // A tap.
    CHECK_FALSE(chord.update(true, 0.1));
    CHECK(chord.holding());
    CHECK_FALSE(chord.update(false, 0.1));
    CHECK_FALSE(chord.holding());
    CHECK(chord.progress() == Approx(0.0));
    // A hold: fires once, on the frame it completes, and not again until released.
    bool fired = false;
    for (int i = 0; i < 9; ++i) {
        fired = fired || chord.update(true, 0.1);
    }
    CHECK_FALSE(fired);
    CHECK(chord.progress() == Approx(0.9).epsilon(1e-6));
    CHECK(chord.update(true, 0.15));
    CHECK_FALSE(chord.update(true, 5.0));
    CHECK_FALSE(chord.update(false, 0.1));
    CHECK_FALSE(chord.update(true, 0.1)); // a fresh press starts from zero
}

TEST_CASE("F-10: Perform says one line when a task is held for the show, and only then", "[ui][perform][f10][adr2417]") {
    st::AgentsSlice agents;
    CHECK(st::performAgentLine(agents).empty());

    st::AgentTask working;
    working.id = "t1";
    working.label = "#1 add fog";
    agents.tasks = {working};
    CHECK(st::performAgentLine(agents).empty());

    st::AgentTask asking = working;
    asking.phase = st::AgentTask::Phase::Held; // held for a decision, not for a show
    agents.tasks = {asking};
    CHECK(st::performAgentLine(agents).empty());

    st::AgentTask held = working;
    held.phase = st::AgentTask::Phase::Held;
    held.heldForShow = true;
    agents.tasks = {held};
    CHECK(st::performAgentLine(agents) == "#1 add fog: held during the show");

    held.finished = true; // a task that ended is no longer held
    agents.tasks = {held};
    CHECK(st::performAgentLine(agents).empty());
}
