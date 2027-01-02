// ADR-3352: a preview replays a bounded stretch before its frame, and a replay can be stopped.

#include "api/jobs.hpp"
#include "app/contact_scan.hpp"
#include "app/engine.hpp"
#include "core/interaction_latency.hpp"
#include "crowd/crowd_world.hpp"
#include "entity/entity.hpp"
#include "scene/composition.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::unique_ptr<app::Engine> engineWithBodies() {
    const fs::path dir = testsupport::processTempDir() / "replay_window";
    fs::create_directories(dir);
    json nodes = json::array();
    json entities = json::array();
    for (int i = 0; i < 2; ++i) {
        const std::string name = "body" + std::to_string(i);
        nodes.push_back({{"name", name}, {"kind", "procedural"},
                         {"procedural", {{"source", {{"kind", "box"}, {"size", {1, 1, 1}}}}}}});
        entities.push_back({{"name", name}, {"node", name}, {"seed", 7 + i},
                            {"behaviors", {{{"kind", "drift"}, {"radius", 0.8}, {"rate", 0.2}},
                                           {{"kind", "spin"}, {"signal", "none"}, {"baseRate", 40.0}, {"damping", 1.5}}}}});
    }
    std::ofstream(dir / "w.scene.json") << json{{"format", "avgen-scene"}, {"version", 1}, {"name", "w"},
                                                {"nodes", nodes}, {"entities", entities}}.dump();
    std::ofstream(dir / "w.json") << json{{"format", "avgen-project"}, {"version", 4},
                                          {"assets", {{"scene", {{"kind", "composition"}, {"path", "w.scene.json"}}}}}}.dump();
    auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
    const auto loaded = engine->loadProject(dir / "w.json");
    INFO((loaded ? std::string() : loaded.error().message));
    REQUIRE(loaded.has_value());
    REQUIRE(engine->composition() != nullptr);
    REQUIRE(engine->composition()->entityWorld().entities().size() == 2);
    return engine;
}

} // namespace

TEST_CASE("a preview's bound: exact up to its limit, the last minute past it", "[late-playhead][adr3352]") {
    CHECK(api::previewReplayWindow(0.0, api::kExactStillSeconds) == 0.0);
    CHECK(api::previewReplayWindow(600.0, api::kExactStillSeconds) == 0.0);
    CHECK(api::previewReplayWindow(600.1, api::kExactStillSeconds) == 60.0);
    CHECK(api::previewReplayWindow(60.0, api::kPreviewReplaySeconds) == 0.0);
    CHECK(api::previewReplayWindow(35000.0, api::kPreviewReplaySeconds) == 60.0);
}

TEST_CASE("a seek with a window replays only the window, and a target inside it is exact", "[late-playhead][adr3352]") {
    const auto engine = engineWithBodies();
    engine->setSeekFrameRate(30.0);
    engine->setReplayWindow(60.0);
    engine->seekSeconds(35000.0);
    auto work = engine->composition()->entityWorld().lastSeekWork();
    CHECK(work.steps == 1800);
    CHECK_FALSE(work.exact);
    CHECK(engine->positionSeconds() == 35000.0);
    engine->seekSeconds(30.0);
    CHECK(engine->composition()->entityWorld().lastSeekWork().exact);
    // Without one, everything from 0.
    engine->setReplayWindow(0.0);
    engine->seekSeconds(100.0);
    work = engine->composition()->entityWorld().lastSeekWork();
    CHECK(work.exact);
    CHECK(work.spanSeconds >= 70.0);
}

TEST_CASE("a seek's replay stops when it is told to", "[late-playhead][adr3352]") {
    const auto engine = engineWithBodies();
    core::ReplayControl control;
    control.stop = true;
    engine->setReplayControl(&control);
    const auto t0 = std::chrono::steady_clock::now();
    engine->seekSeconds(35000.0); // two million steps, if it ran them
    CHECK(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 1.0);
    engine->setReplayControl(nullptr);
}

TEST_CASE("a contact scan leaves the window's latency log alone", "[late-playhead][contact][adr3354]") {
    (void)engineWithBodies(); // writes the project
    core::InteractionLog& log = core::interactions();
    log.clear();
    log.beginWithoutInput(core::Interaction::TimelineDrag);
    log.markCommand();
    const auto scan = app::scanContacts(testsupport::processTempDir() / "replay_window" / "w.json", app::ContactScanKey{.fps = 60.0}, 1.0);
    REQUIRE(scan.has_value());
    log.markFrameVisible(); // files the record only when its presentation has been marked
    CHECK(log.open());
    log.clear();
}

TEST_CASE("a held replay waits between two steps, goes on, and lands where an unheld one does", "[late-playhead][adr3354]") {
    const auto plain = engineWithBodies();
    plain->seekSeconds(9000.0);
    const auto engine = engineWithBodies();
    core::ReplayControl control;
    engine->setReplayControl(&control);
    engine->setOffMainThread(true);
    std::thread worker([&] { engine->seekSeconds(9000.0); });
    while (control.done == 0) {
        std::this_thread::yield();
    }
    control.hold = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(50)); // the step it was in
    const auto pass = control.pass.load();
    const auto done = control.done.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(control.pass.load() == pass);
    CHECK(control.done.load() == done);
    CHECK(done < control.total.load());
    control.hold = false;
    worker.join();
    const auto& a = plain->composition()->entityWorld().entities();
    const auto& b = engine->composition()->entityWorld().entities();
    REQUIRE(a.size() == b.size());
    REQUIRE_FALSE(a.empty());
    for (std::size_t i = 0; i < a.size(); ++i) {
        CHECK(a[i]->visualPosition() == b[i]->visualPosition());
    }
}

TEST_CASE("a crowd with a window starts that far back; without one it runs from its first step", "[late-playhead][crowd][adr3352]") {
    if (!fs::is_regular_file(fs::path(AVGEN_SOURCE_DIR) / "assets" / "imported" / "alien.gltf")) {
        SKIP("the crowd lab's model is not here");
    }
    const fs::path lab = fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "labs" / "crowd";
    fs::path file;
    for (const auto& e : fs::directory_iterator(lab)) {
        if (e.path().string().ends_with(".scene.json") && (file.empty() || e.path() < file)) {
            file = e.path();
        }
    }
    std::ifstream in(file);
    assets::AssetRegistry registry{lab};
    auto comp = scene::Composition::fromJson(json::parse(in), registry);
    REQUIRE(comp.has_value());
    params::ParameterSet parameters;
    params::Modulator modulator;
    (*comp)->attach(parameters, modulator);
    crowd::CrowdWorld& crowd = (*comp)->navigatedCrowd();
    REQUIRE_FALSE(crowd.empty());
    crowd.setReplayWindow(5.0);
    CHECK(crowd.advanceTo(35000.0) == 300);
    CHECK(crowd.step() == 35000 * 60);
    CHECK(crowd.advanceTo(35001.0) == 60); // playing on is not a jump
    core::ReplayControl control;
    control.stop = true;
    crowd.setReplayControl(&control);
    CHECK(crowd.advanceTo(35002.0) == 0);
}
