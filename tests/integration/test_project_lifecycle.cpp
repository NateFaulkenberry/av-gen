// Opening a project, closing it, and opening another one (ADR-440).
//
// The owner asked for this as a lifecycle test rather than a smoke test, and the half that catches
// real bugs is the second one: **A's state must be gone**, not merely B's state present. This
// codebase has had state survive a scene change before -- `Engine::resetCameraState` exists
// precisely because some of it must be explicitly cleared, and ADR-330 was written after eighty
// nodes came back from a project that had deleted one.
//
// ADR-182: a probe that cannot fail proves nothing, so A and B are chosen to be as unlike each
// other as two real projects in this repository get:
//
//                                      A: glowmere-valley-2-multicam   B: hero
//     project file                            675 KB                     1.3 KB
//     serialised parameters                    5,502                         25
//     heroes                                      16                          0
//     camera aim-follow spans                     37                          0
//     shot spans                                  42                          0
//     world effects / atmospherics               yes                         no
//     audio                                      yes                         no
//
// Every assertion below is a fact that is true of exactly one of them, so a leak in either
// direction is a failure rather than a coincidence.

#include "app/engine.hpp"
#include "scene/composition.hpp"
#include "params/parameter.hpp"
#include "params/parameter_set.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

fs::path examples() { return fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures"; }
fs::path projectA() { return examples() / "landscape" / "glowmere-valley-2-multicam.json"; }
fs::path projectB() { return examples() / "hero" / "hero.json"; }

// A parameter that exists in exactly one of the two, checked by name. `fx/aurora/...` is one of
// A's effects (ADR-702: keyed by the effect's id); `sources/turn/rate` is B's procedural source. Neither project has any
// reason to register the other's.
constexpr const char* kOnlyInA = "fx/aurora/baseHeight";
constexpr const char* kOnlyInB = "sources/turn/rate";

bool hasParameter(app::Engine& engine, const char* path) {
    return engine.params().find(path) != nullptr;
}

} // namespace

TEST_CASE("open a project, close it, open another: A's state does not survive into B",
          "[project][lifecycle][regression]") {
#ifndef AVGEN_SOURCE_DIR
    SKIP("AVGEN_SOURCE_DIR not defined");
#else
    if (!fs::exists(projectA()) || !fs::exists(projectB())) {
        SKIP("the example projects are not present");
    }
    app::Engine engine(app::EngineMode::Offline);

    // ---- open A ---------------------------------------------------------------------------------
    auto openedA = engine.loadProject(projectA());
    INFO((openedA ? std::string() : openedA.error().message));
    REQUIRE(openedA.has_value());
    REQUIRE(engine.composition() != nullptr);

    const std::size_t nodesA = engine.composition()->nodes().size();
    const std::size_t heroesA = engine.composition()->heroes().size();
    const std::size_t aimA = engine.composition()->aimFollow().size();
    const std::size_t paramsA = engine.params().size();
    INFO("A: " << nodesA << " nodes, " << heroesA << " heroes, " << aimA << " aim-follow spans, "
               << paramsA << " parameters");

    // Specific facts about A, not "it loaded". Each is zero or absent in B.
    CHECK(engine.projectPath() == projectA());
    CHECK(nodesA > 50);
    CHECK(heroesA > 0);
    CHECK(aimA > 0);
    CHECK(hasParameter(engine, kOnlyInA));
    CHECK_FALSE(hasParameter(engine, kOnlyInB));

    // ---- close it -------------------------------------------------------------------------------
    // File > New is what "close the project" is in this application: there is no other close.
    engine.newProject();
    CHECK(engine.projectPath().empty());
    CHECK(engine.composition() == nullptr); // the orb scene is not a composition
    CHECK_FALSE(hasParameter(engine, kOnlyInA));
    CHECK(engine.timeline().empty());

    // ---- open B ---------------------------------------------------------------------------------
    auto openedB = engine.loadProject(projectB());
    INFO((openedB ? std::string() : openedB.error().message));
    REQUIRE(openedB.has_value());
    REQUIRE(engine.composition() != nullptr);

    const std::size_t nodesB = engine.composition()->nodes().size();
    INFO("B: " << nodesB << " nodes, " << engine.params().size() << " parameters");

    // B is live...
    CHECK(engine.projectPath() == projectB());
    CHECK(hasParameter(engine, kOnlyInB));
    CHECK(nodesB > 0);

    // ...and this is the half that catches the bugs: A is gone.
    CHECK_FALSE(hasParameter(engine, kOnlyInA));
    CHECK(engine.composition()->heroes().empty());
    CHECK(engine.composition()->aimFollow().empty());
    CHECK(nodesB < nodesA);
    CHECK(engine.params().size() < paramsA);
#endif
}

TEST_CASE("opening B directly over A, with no close in between, leaves nothing of A",
          "[project][lifecycle][regression]") {
    // The same assertion without the `newProject()` in the middle, because that is what File > Open
    // actually does -- and a cleanup that only happens in `newProject` would pass the test above
    // and lose to this one.
#ifndef AVGEN_SOURCE_DIR
    SKIP("AVGEN_SOURCE_DIR not defined");
#else
    if (!fs::exists(projectA()) || !fs::exists(projectB())) {
        SKIP("the example projects are not present");
    }
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadProject(projectA()).has_value());
    REQUIRE(engine.composition() != nullptr);
    const std::size_t nodesA = engine.composition()->nodes().size();
    REQUIRE(hasParameter(engine, kOnlyInA));
    REQUIRE(engine.composition()->aimFollow().size() > 0);

    REQUIRE(engine.loadProject(projectB()).has_value());
    REQUIRE(engine.composition() != nullptr);
    CHECK(hasParameter(engine, kOnlyInB));
    CHECK_FALSE(hasParameter(engine, kOnlyInA));
    CHECK(engine.composition()->heroes().empty());
    CHECK(engine.composition()->aimFollow().empty());
    CHECK(engine.composition()->nodes().size() < nodesA);
#endif
}

TEST_CASE("a project is clean when it is opened and dirty once something changes",
          "[project][lifecycle][unsaved]") {
    // The measurement ADR-440 is built on, as an assertion: a load-then-serialise comparison against
    // the file reports every project dirty, and a comparison against the *serialisation* taken at
    // load reports none of them. If a future change makes a load dirty its own project, the prompt
    // starts firing on every close and this fails first.
#ifndef AVGEN_SOURCE_DIR
    SKIP("AVGEN_SOURCE_DIR not defined");
#else
    if (!fs::exists(projectA()) || !fs::exists(projectB())) {
        SKIP("the example projects are not present");
    }
    app::Engine engine(app::EngineMode::Offline);

    for (const fs::path& project : {projectB(), projectA()}) {
        REQUIRE(engine.loadProject(project).has_value());
        INFO("just opened " << project.filename().string());
        // Asked as the application asks it at a close: "something touched me since you last asked".
        CHECK_FALSE(engine.revisions().dirty());
        CHECK_FALSE(engine.compareWithSaved().differs);
        CHECK_FALSE(engine.projectDirtyOnDemand(true));

        // The control (ADR-182): change one number and the same call must say yes. Without this the
        // assertion above would pass on a comparison that returned false unconditionally. Written
        // straight into the parameter, as an editor write that bypasses the edit history would: no
        // revision records it, and the close's comparison is what catches it (ADR-2154).
        params::IParameter* p = engine.params().find("camera/fov");
        REQUIRE(p != nullptr);
        const float fov = p->baseComponent(0);
        p->setBaseComponent(0, fov + 3.0f);
        REQUIRE(p->baseComponent(0) != fov); // the edit actually took (ADR-387)
        CHECK_FALSE(engine.revisions().dirty()); // nothing recorded it...
        const app::SavedComparison seen = engine.compareWithSaved();
        CHECK(seen.unrecorded);                  // ...and the comparison says so, with the path
        CHECK(std::any_of(seen.paths.begin(), seen.paths.end(),
                          [](const std::string& path) { return path.find("camera~1fov") != std::string::npos; }));
        CHECK(engine.projectDirtyOnDemand(true));

        // Putting the value back is the counters' one false positive: dirty until a comparison finds
        // nothing to save, which clears it (ADR-2154, owner decision 2).
        p->setBaseComponent(0, fov);
        CHECK(engine.revisions().dirty());
        CHECK_FALSE(engine.projectDirtyOnDemand(true));
        CHECK_FALSE(engine.revisions().dirty());
    }

    // A save clears it, and the state survives a round trip through the disk (ADR-225/350).
    const fs::path out = testsupport::processTempDir() / "lifecycle-roundtrip.json";
    engine.bumpProjectRevision(); // an authored change, so the save has something to clear
    REQUIRE(engine.revisions().dirty());
    REQUIRE(engine.saveProject(out).has_value());
    CHECK_FALSE(engine.revisions().dirty());
    CHECK_FALSE(engine.projectDirtyOnDemand(true));

    app::Engine reopened(app::EngineMode::Offline);
    REQUIRE(reopened.loadProject(out).has_value());
    CHECK_FALSE(reopened.revisions().dirty());
    CHECK_FALSE(reopened.projectDirtyOnDemand(true));

    // A new project is clean: there is nothing in it yet to lose.
    reopened.bumpProjectRevision();
    reopened.newProject();
    CHECK_FALSE(reopened.revisions().dirty());
    CHECK_FALSE(reopened.projectDirtyOnDemand(true));

    std::error_code ec;
    fs::remove(out, ec);
#endif
}

TEST_CASE("the engine's own writeback does not dirty an untouched project",
          "[project][lifecycle][unsaved]") {
    // The measured drift, asserted. Playing 600 frames of Glowmere Valley 2 Multi-Camera with no
    // input moves 18 hero position components and two `particles/visitor-beam` parameter bases --
    // ADR-386's per-frame writeback and the entity simulation. A prompt that fired on those would
    // fire on every close of a project nobody had touched, and that is the failure the brief calls
    // worse than having no prompt at all.
#ifndef AVGEN_SOURCE_DIR
    SKIP("AVGEN_SOURCE_DIR not defined");
#else
    if (!fs::exists(projectA())) {
        SKIP("Glowmere Valley 2 Multi-Camera is not present");
    }
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadProject(projectA()).has_value());
    engine.setViewport(1920, 1080);

    double t = 0.0;
    const double dt = 1.0 / 30.0;
    const auto play = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            FrameTime ft{};
            ft.renderTime = t;
            ft.deltaTime = dt;
            t += dt;
            engine.update(ft);
        }
    };

    play(600);
    INFO("after 20 s of playback with no input");
    // ADR-2154: the engine's own writeback bumps no revision...
    CHECK_FALSE(engine.revisions().dirty());
    // ...and the close's comparison, untouched, absorbs whatever it moved.
    CHECK_FALSE(engine.projectDirtyOnDemand(false));

    // The control (ADR-182), and the one that matters most: an edit made *during* playback is not
    // absorbed by the same mechanism. Without this, "the drift is ignored" and "everything is
    // ignored" would be the same passing test -- and the second one silently loses work.
    params::IParameter* p = engine.params().find("camera/fov");
    REQUIRE(p != nullptr);
    const float fov = p->baseComponent(0);
    p->setBaseComponent(0, fov + 5.0f);
    REQUIRE(p->baseComponent(0) != fov); // the edit actually took (ADR-387)
    CHECK(engine.projectDirtyOnDemand(true));
    // ...and it stays dirty across further playback: once adopted it is a revision, and nothing the
    // engine does on its own moves a revision back.
    play(120);
    CHECK(engine.revisions().dirty());
    CHECK(engine.projectDirtyOnDemand(false));
#endif
}

TEST_CASE("a close during playback, with no periodic sample, still answers correctly",
          "[project][lifecycle][unsaved][adr952]") {
    // ADR-952: the periodic sample does not run while the transport plays, so a close in the middle
    // of a film measures once, on demand, over the whole playback. Both directions must hold from
    // that one measurement: the engine's own writes during a long untouched playback are absorbed
    // (no spurious prompt), and an edit made mid-playback is reported (no lost work).
    //
    // Measured while writing ADR-952: 600 frames of this project, and 300 frames of Glowmere Valley
    // 3 from 0 s, 85.8 s and 194.7 s, now drift by **zero** paths -- the 20 paths ADR-440 measured
    // on 2026-09-20 no longer move. So the engine's writeback is stood in for by the thing it is: a
    // parameter base written with nothing touching the application. The same write, reported as a
    // touch, is the edit section's control (ADR-182).
#ifndef AVGEN_SOURCE_DIR
    SKIP("AVGEN_SOURCE_DIR not defined");
#else
    if (!fs::exists(projectA())) {
        SKIP("Glowmere Valley 2 Multi-Camera is not present");
    }
    double t = 0.0;
    const double dt = 1.0 / 30.0;
    // Playback as ADR-952 has it: frames advance, and nothing samples.
    const auto play = [&](app::Engine& engine, int frames) {
        for (int i = 0; i < frames; ++i) {
            FrameTime ft{};
            ft.renderTime = t;
            ft.deltaTime = dt;
            t += dt;
            engine.update(ft);
        }
    };

    SECTION("an untouched playback is absorbed in one on-demand sample") {
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadProject(projectA()).has_value());
        engine.setViewport(1920, 1080);
        const nlohmann::json opened = engine.projectDocument(engine.projectPath());
        play(engine, 300);
        // The engine writing its own state mid-playback, as ADR-386's writeback does.
        params::IParameter* p = engine.params().find("camera/fov");
        REQUIRE(p != nullptr);
        p->setBaseComponent(0, p->baseComponent(0) + 5.0f);
        play(engine, 300);
        // The document did move, so "absorbed" below is not "there was nothing to absorb".
        REQUIRE(engine.projectDocument(engine.projectPath()) != opened);
        // The close, as `Application::requestClose` asks it after an untouched playback.
        CHECK_FALSE(engine.projectDirtyOnDemand(/*touchedSinceSave=*/false));
    }

    SECTION("an edit made mid-playback is reported by the close") {
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadProject(projectA()).has_value());
        engine.setViewport(1920, 1080);
        play(engine, 300);
        params::IParameter* p = engine.params().find("camera/fov");
        REQUIRE(p != nullptr);
        const float fov = p->baseComponent(0);
        p->setBaseComponent(0, fov + 5.0f);
        REQUIRE(p->baseComponent(0) != fov); // the edit actually took (ADR-387)
        play(engine, 300);
        // A write no revision recorded: the title's answer is "clean"...
        CHECK_FALSE(engine.revisions().dirty());
        // ...which is why a close never trusts it alone: measured on demand, with the touch the
        // window kept, the edit is there.
        CHECK(engine.projectDirtyOnDemand(/*touchedSinceSave=*/true));
        // And from then on it is a revision.
        play(engine, 60);
        CHECK(engine.revisions().dirty());
    }
#endif
}

// QA pass 2: opening Hyperspace over Glitch Signal logged "timeline: unknown targets: procedural/wallL/..." -- Glitch
// Signal's tracks, bound against Hyperspace's parameters by the rebinds in the middle of the load -- and the warning
// was counted against Hyperspace. The last project's timeline is cleared before anything of the new one binds.
TEST_CASE("opening B over A never binds A's timeline against B", "[project][lifecycle][timeline][regression]") {
#ifndef AVGEN_SOURCE_DIR
    SKIP("AVGEN_SOURCE_DIR not defined");
#else
    const fs::path a = examples() / "live-stages" / "glitch-signal.json";
    const fs::path b = examples() / "hyperspace" / "hyperspace.json";
    REQUIRE(fs::exists(a));
    REQUIRE(fs::exists(b));
    app::Engine fresh(app::EngineMode::Offline);
    REQUIRE(fresh.loadProject(b).has_value());
    const std::vector<std::string> alone = fresh.projectWarnings();

    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadProject(a).has_value());
    REQUIRE(!engine.timeline().empty());
    REQUIRE(engine.loadProject(b).has_value());
    for (const std::string& w : engine.projectWarnings()) {
        INFO(w);
        CHECK(w.find("unknown targets") == std::string::npos);
    }
    CHECK(engine.projectWarnings() == alone); // B's warnings are B's, whatever was open before
#endif
}

// QA pass 2: a project made to be played live has no analysed track until its input opens, after the load, so the
// load's liveness report called every audio route dead ("the project has no analysed audio, so 'audio.treble' never
// moves"): a hundred-odd log lines on Talking Heads in every live run. A live project's audio is its input.
TEST_CASE("a live project's audio routes are not reported dead before its input opens",
          "[project][liveness][regression]") {
#ifndef AVGEN_SOURCE_DIR
    SKIP("AVGEN_SOURCE_DIR not defined");
#else
    const fs::path live = examples() / "live-stages" / "talking-heads.json";
    REQUIRE(fs::exists(live));
    for (const app::EngineMode mode : {app::EngineMode::Offline, app::EngineMode::Live}) {
        app::Engine engine(mode);
        REQUIRE(engine.loadProject(live).has_value());
        REQUIRE(engine.projectIsLive());
        int silent = 0;
        for (const scene::AuditEntry& entry : engine.auditRoutes().routes) {
            for (const auto& f : entry.findings) {
                silent += f.rule == "silent-source" ? 1 : 0;
            }
        }
        CHECK(silent == 0);
    }
#endif
}
