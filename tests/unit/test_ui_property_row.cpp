// ADR-2406 (Phase E, E-1): the property row's logic, and its Session halves (the 10 Hz reader and the gesture binding)
// against a real engine and the operator session, with this thread as the host thread.

#include "api/session.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "ui/kit/property_row_logic.hpp"
#include "ui/kit/row_session.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/tool_ids.gen.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <filesystem>

using namespace avgen;
using Catch::Matchers::WithinAbs;
using nlohmann::json;
namespace kit = avgen::ui::kit;
namespace us = avgen::ui::session;
namespace tool = avgen::ui::session::tool;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {
fs::path helixScene() { return fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json"; }
double baseOf(app::Engine& e, const char* path) { return static_cast<double>(e.params().find(path)->baseComponent(0)); }

struct Rig {
    app::Engine engine{app::EngineMode::Offline};
    app::EditSystem edits;
    api::LocalHost host{engine};
    std::unique_ptr<us::OperatorSession> op;
    std::unique_ptr<us::SessionClient> client;
    Rig() {
        REQUIRE(engine.loadFile(helixScene()).has_value());
        edits.attach(&engine);
        auto r = us::OperatorSession::create(host, engine, edits, us::operatorSessionOptions({}));
        REQUIRE(r.has_value());
        op = std::move(*r);
        op->session().pump();
        client = std::make_unique<us::SessionClient>(op->session());
    }
};
} // namespace

TEST_CASE("A parameter row says base, modulated, key, routes, reset and the override", "[ui][kit][row]") {
    const json p = {{"path", "scene/fog/density"}, {"kind", "float"}, {"value", 0.42}, {"modulatedValue", 0.51},
                    {"label", "Density"}, {"default", 0.1}, {"softMin", 0.0}, {"softMax", 1.0}, {"hardMin", 0.0},
                    {"hardMax", 2.0}, {"modulatable", true}, {"automated", true},
                    {"overridden", {"modulation route 'kick' -> 'scene/fog/density' replaces this value", "second"}}};
    auto f = kit::parseRowFacts(p);
    REQUIRE(f.has_value());
    f->routes = 2;
    const kit::RowView v = kit::rowView(*f);
    CHECK(v.label == "Density");
    CHECK(v.base == "0.42");
    CHECK(v.modulated == "0.51");
    CHECK(v.keyed);
    CHECK(v.routeTip.find("2 modulation routes") != std::string::npos);
    CHECK_FALSE(v.keyHere);
    CHECK(v.canReset);
    CHECK(v.warning == "A modulation route sets this on every frame. 1 more changes it too.");
    // In words for a person: no path, and the unit stands after the number, not in the name.
    f->overridden = {"the timeline sets 'nodes/downtown/visible' on every frame, over this value"};
    f->label = "Azimuth (deg)";
    CHECK(kit::rowView(*f).warning == "The timeline sets this on every frame.");
    CHECK(kit::rowView(*f).label == "Azimuth");
    CHECK(kit::rowView(*f).base == "0.42 deg");
    CHECK(kit::rowValueFormat(*f, f->base) == "%.3g deg");
    f->label = "Rotation (deg)"; // three numbers side by side have no room for it
    f->base = {0.0f, 90.0f, 0.0f};
    f->modulated.clear();
    CHECK(kit::rowView(*f).label == "Rotation");
    CHECK(kit::rowView(*f).base == "(0, 90, 0)");

    // A modulated value that prints as the base is not a difference; no label reads from the path.
    json q = {{"path", "scene/fogDensity"}, {"value", 0.5}, {"modulatedValue", 0.50001}};
    const auto g = kit::parseRowFacts(q);
    REQUIRE(g.has_value());
    CHECK(g->modulated.empty());
    CHECK(kit::rowView(*g).label == "Fog density");
    CHECK_FALSE(kit::parseRowFacts(json{{"path", "x"}}).has_value());
    CHECK(kit::humaniseName("fogColor") == "Fog colour");
    CHECK(kit::humaniseName("colorize") == "Colorize");
    CHECK(kit::formatRowValues({0.5f, 0.25f, 1.0f}) == "(0.5, 0.25, 1)");
}

TEST_CASE("The row menu carries gates and MIDI Learn, and a refusal reads as one line", "[ui][kit][row]") {
    kit::RowFacts f = *kit::parseRowFacts(json{{"path", "a/b"}, {"value", 0.5}, {"default", 0.5}, {"modulatable", true}});
    kit::RowGates gates;
    gates.edit = us::Gate{us::GateState::Busy, "Not during a show", "Waits for the show to stop"};
    gates.addKey = us::Gate::ok();
    auto menu = kit::rowMenu(f, gates);
    REQUIRE(menu.size() == 5);
    CHECK(menu[0].action == kit::RowAction::Reset);
    CHECK(menu[0].gate.state == us::GateState::Busy);
    CHECK(menu[3].action == kit::RowAction::MidiLearn);
    CHECK(menu[3].gate.enabled());
    CHECK(std::string(kit::rowActionLabel(menu[3].action)) == "MIDI Learn...");
    CHECK(menu[4].gate.state == us::GateState::Disabled); // no route
    gates.edit = us::Gate::ok();
    CHECK(kit::rowMenu(f, gates)[0].gate.state == us::GateState::Disabled); // already default
    CHECK(kit::refusalNotice("Fog", "Not during a show", "Waits for the show to stop") ==
          "Fog was not changed: Not during a show (Waits for the show to stop)");

    kit::PollGate poll;
    const auto t0 = Clock::now();
    CHECK(poll.due(t0));
    CHECK_FALSE(poll.due(t0 + std::chrono::milliseconds{50}));
    CHECK(poll.due(t0 + std::chrono::milliseconds{100}));
}

TEST_CASE("The reader polls at 10 Hz, only while rows are drawn", "[ui][kit][row][session]") {
    Rig r;
    kit::RowReader reader(*r.client);
    const std::vector<std::string> paths = {"scene/volumeDensity"};
    auto t = Clock::now();
    for (int frame = 0; frame < 100; ++frame) { // 100 frames at 60 fps: 1.6 s
        r.client->beginFrame();
        reader.update(t, paths);
        t += std::chrono::milliseconds{16};
    }
    CHECK(reader.polls() >= 14);
    CHECK(reader.polls() <= 18);
    r.client->beginFrame();
    reader.update(t, paths);
    const kit::RowFacts* f = reader.facts("scene/volumeDensity");
    REQUIRE(f != nullptr);
    CHECK_THAT(static_cast<double>(f->base[0]), WithinAbs(baseOf(r.engine, "scene/volumeDensity"), 1e-5));
    reader.setRoutes({{"scene/volumeDensity", 3}});
    CHECK(reader.facts("scene/volumeDensity")->routes == 3);
    const auto before = reader.polls();
    for (int frame = 0; frame < 50; ++frame) { // nothing drawn: nothing read
        r.client->beginFrame();
        reader.update(t, {});
        t += std::chrono::milliseconds{16};
    }
    CHECK(reader.polls() == before);
}

TEST_CASE("A row drag is one history entry; Esc commits nothing", "[ui][kit][row][gesture]") {
    Rig r;
    const char* path = "scene/volumeDensity";
    const double v0 = baseOf(r.engine, path);
    kit::RowGesture g(*r.client);
    const auto now = Clock::now();

    SECTION("press, drag, release") {
        REQUIRE(g.press(us::Gate::ok(), "Fog density", path, {static_cast<float>(v0)}, now));
        for (int i = 0; i < 30; ++i) {
            g.drag({0.1f + 0.01f * static_cast<float>(i)});
            r.client->beginFrame();
        }
        CHECK(g.release(now));
        CHECK(r.edits.history().undoSize() == 1);
        CHECK(r.edits.history().undoLabel() == "Fog density");
        CHECK(r.edits.history().undoEntries().back().command->affected.is_object());
        CHECK(g.phase() == kit::RowGesture::Phase::Idle);
        CHECK_THAT(baseOf(r.engine, path), WithinAbs(0.39, 1e-5));
    }
    SECTION("Esc puts the value back and records nothing") {
        REQUIRE(g.press(us::Gate::ok(), "Fog density", path, {static_cast<float>(v0)}, now));
        g.drag({0.9f});
        r.client->beginFrame();
        g.cancel();
        CHECK(r.edits.history().undoSize() == 0);
        CHECK_THAT(baseOf(r.engine, path), WithinAbs(v0, 1e-5));
        CHECK_FALSE(g.active());
    }
    SECTION("a refused press snaps back with a notice and writes nothing") {
        const std::optional<us::Gate> busy =
            us::Gate{us::GateState::Busy, "Not during a show: x", "Waits for the show to stop"};
        REQUIRE(busy.has_value());
        CHECK_FALSE(g.press(*busy, "Fog density", path, {static_cast<float>(v0)}, now));
        CHECK(g.phase() == kit::RowGesture::Phase::Refused);
        REQUIRE(g.snapBack() != nullptr);
        g.drag({0.9f}); // ignored
        r.client->beginFrame();
        REQUIRE(g.notice(now) != nullptr);
        CHECK(g.notice(now)->find("Not during a show") != std::string::npos);
        CHECK(g.notice(now + std::chrono::seconds{10}) == nullptr);
        CHECK_FALSE(g.release(now));
        CHECK(r.edits.history().undoSize() == 0);
        CHECK_THAT(baseOf(r.engine, path), WithinAbs(v0, 1e-5));
    }
    SECTION("the writer guard refuses the press at the session") {
        r.client->setWriteGate([] { return std::string("Claude is working"); });
        REQUIRE(g.press(us::Gate::ok(), "Fog density", path, {static_cast<float>(v0)}, now)); // begin is not a write
        g.drag({0.9f});
        r.client->beginFrame(); // the value is refused here
        g.poll(now);
        REQUIRE(g.notice(now) != nullptr);
        CHECK(g.snapBack() != nullptr);
        g.release(now);
        CHECK(r.edits.history().undoSize() == 0);
        CHECK_THAT(baseOf(r.engine, path), WithinAbs(v0, 1e-5));
    }
    SECTION("reset is one entry labelled Reset") {
        REQUIRE(g.press(us::Gate::ok(), "Fog density", path, {static_cast<float>(v0)}, now));
        g.drag({0.77f});
        REQUIRE(g.release(now));
        REQUIRE(g.reset(us::Gate::ok(), "Fog density", path, now));
        CHECK(r.edits.history().undoSize() == 2);
        CHECK(r.edits.history().undoLabel() == "Reset Fog density");
    }
}
