// ADR-2297: the canvas's "Opening" pill clears at the top of the frame after ANY project load, whoever started it.
//
// The owner's report: on main 243c24b4b the pill read "Opening  -- Finishing (9/9)" for ever after a project opened.
// The engine's load reporter turned it on for every load, and only the legacy deferred open turned it off, so a load
// started any other way (Home, Recent, Overview, a start-up --project, the operator session's project.open) left it on.
// These cases drive the real loads through the indicator exactly as Application wires it: the reporter calls
// `reported`, and every frame calls `frameStarted(openPending)` after servicing the deferred open.

#include "api/session.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "ui/load_indicator.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/session_client.hpp"
#include "ui/session/tool_ids.gen.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>

using namespace avgen;
using nlohmann::json;
namespace us = avgen::ui::session;
namespace tool = avgen::ui::session::tool;
namespace fs = std::filesystem;

namespace {

fs::path exampleProject() {
    return fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "response-board" / "audio-response-lab.json";
}

void wire(app::Engine& engine, ui::LoadIndicator& pill) {
    engine.setLoadReporter([&pill](const app::Engine::LoadStage& at) { pill.reported(at.name, at.index, at.count); });
}

} // namespace

TEST_CASE("The Opening pill: shown while an open waits for its frame, cleared at the top of the next frame",
          "[ui][load-indicator]") {
    ui::LoadIndicator pill;
    CHECK(pill.text().empty());

    pill.requested("tide-garden.json");
    CHECK(pill.text() == "Opening tide-garden.json");
    pill.frameStarted(true); // the open has not been serviced yet: it stays
    CHECK(pill.active);
    pill.reported("Finishing", 8, 9);
    CHECK(pill.text() == "Opening tide-garden.json -- Finishing (9/9)");
    pill.frameStarted(false); // serviced: nothing can be loading at the top of a frame
    CHECK_FALSE(pill.active);
    CHECK(pill.text().empty());

    // A load the reporter alone announced has no name, and its text has no gap where the name would be.
    pill.reported("Building the scene", 3, 9);
    CHECK(pill.text() == "Opening -- Building the scene (4/9)");
}

TEST_CASE("Every project load clears the pill on the next frame: a direct engine load, the operator session's "
          "project.open, and a failed open",
          "[ui][load-indicator]") {
    SECTION("a load started straight through the engine (start-up --project, the legacy paths' own load)") {
        app::Engine engine(app::EngineMode::Offline);
        ui::LoadIndicator pill;
        wire(engine, pill);
        REQUIRE(engine.loadProject(exampleProject()).has_value());
        CHECK(pill.active); // the reporter's last word is "Finishing"; this is the state that used to stick
        CHECK(pill.stage == "Finishing");
        pill.frameStarted(false);
        CHECK_FALSE(pill.active);
        CHECK(pill.text().empty());
    }
    SECTION("a load started by the operator session (Home, New, Open, Recent, Overview all end here)") {
        app::Engine engine(app::EngineMode::Offline);
        app::EditSystem edits;
        edits.attach(&engine);
        api::LocalHost host(engine);
        us::OperatorRoots roots;
        roots.readRoots = {fs::path(AVGEN_SOURCE_DIR)};
        auto op = us::OperatorSession::create(host, engine, edits, us::operatorSessionOptions(roots));
        REQUIRE(op.has_value());
        us::SessionClient client((*op)->session());
        ui::LoadIndicator pill;
        wire(engine, pill);
        const auto opened = client.call(tool::project_open, json{{"path", exampleProject().string()}});
        REQUIRE(opened.result().success);
        // Whatever the session's open reported (on 1655742d4 it does not pass through the reporter at all; gate 8
        // found the earlier expectation wrong), the next frame leaves no pill behind.
        pill.frameStarted(false);
        CHECK_FALSE(pill.active);
    }
    SECTION("a failed open") {
        app::Engine engine(app::EngineMode::Offline);
        ui::LoadIndicator pill;
        wire(engine, pill);
        CHECK_FALSE(engine.loadProject(fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures" / "no-such-project.json").has_value());
        CHECK(pill.active); // the stage it reached
        pill.frameStarted(false);
        CHECK_FALSE(pill.active);
    }
}
