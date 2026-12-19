// ADR-3072: a project open prepared on a worker, then committed on the main thread.
//
// The prepare may only warm what the load reads. These pin the three things that makes true: a prepared open
// installs the same project a plain one does; the load really takes the prepared work (the scene assets are the
// prepare's own objects); and the prepare runs beside a live engine without touching it -- the last is the case the
// TSan build exists for (tsan preset: `avgen_tests "[adr3072]"`).

#include "app/engine.hpp"
#include "app/project_prepare.hpp"
#include "audio/audio_file.hpp"
#include "core/time.hpp"
#include "scene/composition.hpp"
#include "support/gltf_fixture.hpp"
#include "support/synth.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

// A project with everything the prepare handles: a song, two stems, a `sonic` block (timbre), and a composition
// whose glTF node and procedural mesh node load two different files. Saved by an engine, so it is a project as the
// application writes one.
struct Show {
    fs::path dir;
    fs::path project;
    fs::path stage;
    explicit Show(const std::string& name) {
        dir = testsupport::processTempDir() / ("background_open_" + name);
        fs::remove_all(dir);
        fs::create_directories(dir / "media");
        constexpr std::uint32_t rate = 48000;
        constexpr std::size_t frames = rate * 6;
        const auto beat = testsupport::clickTrack(120.0f, rate, frames);
        const auto bass = testsupport::sine(55.0f, rate, frames, 0.5f);
        const auto hat = testsupport::whiteNoise(frames, 0.05f, 7);
        const auto write = [&](const std::vector<float>& mono, const char* file) {
            const auto wav = audio::AudioFile::fromInterleaved(testsupport::interleave(mono, 2), 2, rate);
            REQUIRE(wav.writeWav(dir / "media" / file).has_value());
        };
        write(testsupport::mix(testsupport::mix(beat, bass), hat), "song.wav");
        write(bass, "bass.wav");
        write(testsupport::mix(beat, hat), "drums.wav");
        const auto tri = testsupport::writeTriangleGlb("background_open_tri_" + name);
        fs::copy_file(tri, dir / "media" / "tri.glb", fs::copy_options::overwrite_existing);
        fs::copy_file(tri, dir / "media" / "rock.glb", fs::copy_options::overwrite_existing);
        stage = dir / "media" / "stage.json";
        std::ofstream(stage) << R"({"format":"avgen-scene","version":1,"name":"stage","nodes":[
            {"name":"a","kind":"gltf","asset":"tri.glb"},
            {"name":"rocks","kind":"procedural","procedural":{"source":{"kind":"mesh","asset":"rock.glb"}}}]})";
        project = dir / "show.json";
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadAudio(dir / "media" / "song.wav").has_value());
        engine.setStems({audio::StemSource{.key = "bass", .label = "Bass", .file = dir / "media" / "bass.wav"},
                         audio::StemSource{.key = "drums", .label = "Drums", .file = dir / "media" / "drums.wav"}});
        REQUIRE(engine.loadComposition(stage).has_value());
        REQUIRE(engine.saveProject(project).has_value());
        // A `sonic` block, so the open analyses the song's timbre too.
        std::ifstream in(project);
        nlohmann::json doc = nlohmann::json::parse(in);
        in.close();
        doc["sonic"] = nlohmann::json::object();
        std::ofstream(project) << doc.dump(2);
    }
};

void requireSameProject(app::Engine& a, app::Engine& b) {
    REQUIRE(a.track() != nullptr);
    REQUIRE(b.track() != nullptr);
    CHECK(a.track()->frames() == b.track()->frames());
    REQUIRE(a.stems().size() == b.stems().size());
    for (std::size_t i = 0; i < a.stems().size(); ++i) {
        REQUIRE(a.stems()[i].track != nullptr);
        REQUIRE(b.stems()[i].track != nullptr);
        CHECK(a.stems()[i].source.key == b.stems()[i].source.key);
        CHECK(a.stems()[i].track->frames() == b.stems()[i].track->frames());
    }
    const auto& ma = a.scene().meshes;
    const auto& mb = b.scene().meshes;
    REQUIRE(ma.size() == mb.size());
    for (std::size_t i = 0; i < ma.size(); ++i) {
        REQUIRE(ma[i].vertices.size() == mb[i].vertices.size());
        CHECK(std::memcmp(ma[i].vertices.data(), mb[i].vertices.data(),
                          ma[i].vertices.size() * sizeof(scene::Vertex)) == 0);
        CHECK(ma[i].indices == mb[i].indices);
    }
    CHECK(a.params().size() == b.params().size());
}

} // namespace

TEST_CASE("a prepared open installs the project a plain open installs, from the prepare's own work",
          "[adr3072][project]") {
    Show show("same");
    app::Engine plain(app::EngineMode::Offline);
    REQUIRE(plain.loadProject(show.project).has_value());

    std::atomic<bool> cancel{false};
    int stages = 0;
    app::PreparedProject prepared =
        app::prepareProject(show.project, cancel, [&](const app::PrepareProgress& at) {
            ++stages;
            CHECK(at.count == 3);
            CHECK(!at.stage.empty());
        });
    CHECK(stages >= 2);
    CHECK_FALSE(prepared.cancelled);
    CHECK(prepared.project);
    REQUIRE(prepared.registry != nullptr);
    CHECK(prepared.registry->sceneCount() == 2); // tri.glb (the glTF node) and rock.glb (the procedural's mesh)
    CHECK(prepared.clips.size() == 1);
    // The prepare's scene for the glTF node: the load must install this object, not load the file again.
    const auto tri = prepared.registry->loadScene(show.dir / "media" / "tri.glb");
    REQUIRE(tri.has_value());
    const auto preparedTri = *tri;

    app::Engine prepared2(app::EngineMode::Offline);
    prepared2.adoptPrepared(std::move(prepared));
    REQUIRE(prepared2.loadProject(show.project).has_value());
    requireSameProject(plain, prepared2);
    // The glTF node's scene is the prepared object itself: the load adopted it rather than reading the file again.
    REQUIRE(prepared2.composition() != nullptr);
    const scene::CompositionNode* a = prepared2.composition()->findNode("a");
    REQUIRE(a != nullptr);
    CHECK(a->sceneAsset.get() == preparedTri.get());
    // The song and the stems were analysed by the prepare (or by the plain open before it): the load read them.
    CHECK(prepared2.stems()[0].fromCache);
    CHECK(prepared2.stems()[1].fromCache);
}

TEST_CASE("a cancelled prepare says so and is not adopted; a file that is not a project prepares nothing",
          "[adr3072][project]") {
    Show show("cancel");
    std::atomic<bool> cancel{true};
    const app::PreparedProject cancelled = app::prepareProject(show.project, cancel, {});
    CHECK(cancelled.cancelled);
    CHECK(cancelled.registry == nullptr);

    std::atomic<bool> go{false};
    const app::PreparedProject scene = app::prepareProject(show.stage, go, {});
    CHECK_FALSE(scene.cancelled);
    CHECK_FALSE(scene.project);
    CHECK(scene.registry == nullptr);
    CHECK(scene.clips.size() == 0);
    CHECK(scene.done.empty());

    // The threaded runner: cancelled at once, it finishes on its own, and its products are marked cancelled.
    app::ProjectPrepare runner(show.project);
    runner.cancel();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!runner.finished() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(runner.finished());
    CHECK(runner.take().cancelled);
    CHECK(runner.take().path.empty()); // taken once
}

TEST_CASE("a project prepares on a worker while another engine runs, then commits on this thread",
          "[adr3072][project][threads]") {
    Show showing("showing");
    Show next("next");
    // The open project: playing frames on this thread for the whole prepare, as the application's main loop does.
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadProject(showing.project).has_value());
    FixedStepClock clock(60.0);
    app::ProjectPrepare prepare(next.project);
    int framesWhilePreparing = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    while (!prepare.finished() && std::chrono::steady_clock::now() < deadline) {
        engine.update(engine.tick(clock));
        ++framesWhilePreparing;
        static_cast<void>(prepare.progress());
    }
    REQUIRE(prepare.finished());
    CHECK(framesWhilePreparing > 0);
    // The commit, as Application::commitOpen does it: adopt, then the load on this thread.
    app::PreparedProject prepared = prepare.take();
    REQUIRE_FALSE(prepared.cancelled);
    engine.adoptPrepared(std::move(prepared));
    REQUIRE(engine.loadProject(next.project).has_value());
    for (int i = 0; i < 10; ++i) {
        engine.update(engine.tick(clock));
    }
    app::Engine plain(app::EngineMode::Offline);
    REQUIRE(plain.loadProject(next.project).has_value());
    requireSameProject(plain, engine);
}
