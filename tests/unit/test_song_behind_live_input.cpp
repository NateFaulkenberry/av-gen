// A project that holds a song, with a live input open: the song is not played or analysed against, the project keeps it,
// closing the input brings it back, and what agents read says so. A `Pulled` player opens no output device and the
// input is the synthetic capture backend: nothing real is opened.

#include "ai/context.hpp"
#include "ai/engine_tools.hpp"
#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "ai/transaction.hpp"
#include "app/engine.hpp"
#include "audio/audio_file.hpp"
#include "audio/synthetic_capture.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kRate = 48000;
constexpr double kSeconds = 4.0;

fs::path freshDir(const char* name) {
    const fs::path dir = testsupport::processTempDir() / "song-behind-input" / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "audio");
    return dir;
}

fs::path writeSong(const fs::path& path) {
    std::vector<float> mono(static_cast<std::size_t>(kSeconds * kRate));
    for (std::size_t i = 0; i < mono.size(); ++i) {
        mono[i] = 0.5f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 220.0 * static_cast<double>(i) / kRate));
    }
    REQUIRE(audio::AudioFile::fromInterleaved(std::move(mono), 1, kRate).writeWav(path).has_value());
    return path;
}

struct Live {
    app::Engine engine{app::EngineMode::Live};
    Live() {
        engine.setLiveControl(false);
        engine.setAudioPlayer(std::make_unique<audio::AudioPlayer>(audio::AudioPlayer::Output::Pulled));
    }
    void openInput() {
        audio::SyntheticCaptureConfig config;
        config.realtime = false;
        REQUIRE(engine.useAudioInputBackend(std::make_unique<audio::SyntheticCapture>(config)).has_value());
    }
    // What the speakers would get over the next 100 ms.
    float loudest() {
        std::vector<float> out(2 * kRate / 10, 0.0f);
        engine.player()->pull(out);
        float peak = 0.0f;
        for (const float s : out) {
            peak = std::max(peak, std::abs(s));
        }
        return peak;
    }
};

// A saved project whose song is in <project>/audio/, as an import leaves it.
struct Saved {
    fs::path dir;
    fs::path project;
    json assets;
};

Saved savedProject(const char* name) {
    Saved s;
    s.dir = freshDir(name);
    s.project = s.dir / "p.json";
    Live live;
    REQUIRE(live.engine.loadAudio(writeSong(s.dir / "audio" / "song.wav")).has_value());
    REQUIRE(live.engine.saveProject(s.project).has_value());
    s.assets = live.engine.projectDocument(s.project).at("assets");
    REQUIRE(s.assets.contains("audio"));
    return s;
}

void checkNotPlayed(Live& live) {
    CHECK_FALSE(live.engine.hasAudio());
    CHECK(live.engine.audioFile() == nullptr);
    CHECK(live.engine.track() == nullptr);
    CHECK_FALSE(live.engine.player()->hasSource());
    REQUIRE(live.engine.play().has_value());
    CHECK_FALSE(live.engine.player()->isPlaying());
    CHECK(live.loudest() == 0.0f);
    live.engine.pause();
    live.engine.seekSeconds(1.0);
    live.engine.togglePlay();
    CHECK(live.loudest() == 0.0f);
    live.engine.stop();
}

void checkBack(Live& live) {
    REQUIRE(live.engine.hasAudio());
    CHECK_FALSE(live.engine.songSetAside());
    CHECK(live.engine.audioDurationSeconds() == Catch::Approx(kSeconds).margin(0.01));
    CHECK(live.engine.durationSeconds() == Catch::Approx(kSeconds).margin(0.01));
    CHECK(live.engine.audioPath().filename() == "song.wav");
    REQUIRE(live.engine.track() != nullptr);
    CHECK_FALSE(live.engine.track()->empty());
    REQUIRE(live.engine.player()->hasSource());
    live.engine.stop();
    REQUIRE(live.engine.play().has_value());
    CHECK(live.loudest() > 0.1f);
    live.engine.stop();
}

} // namespace

TEST_CASE("live input opened over a loaded project: the song is not played, is kept, and comes back", "[audio][live-input][song]") {
    const Saved saved = savedProject("after-load");
    Live live;
    REQUIRE(live.engine.loadProject(saved.project).has_value());
    checkBack(live);
    live.openInput();
    checkNotPlayed(live);
    CHECK(live.engine.songSetAside());
    CHECK(live.engine.setAsideSongName() == "song.wav");
    CHECK(live.engine.projectDocument(saved.project).at("assets") == saved.assets);
    live.engine.stopAudioInput();
    checkBack(live);
}

TEST_CASE("a project loaded while a live input is open: the same", "[audio][live-input][song]") {
    const Saved saved = savedProject("before-load");
    Live live;
    live.openInput();
    REQUIRE(live.engine.loadProject(saved.project).has_value());
    checkNotPlayed(live);
    CHECK(live.engine.songSetAside());
    CHECK(live.engine.audioInput() != nullptr);
    CHECK(live.engine.projectDocument(saved.project).at("assets") == saved.assets);
    live.engine.stopAudioInput();
    checkBack(live);
}

TEST_CASE("a song imported while a live input is open joins the project and is not played", "[audio][live-input][song]") {
    const fs::path dir = freshDir("import");
    const fs::path song = writeSong(dir / "audio" / "song.wav");
    Live live;
    live.openInput();
    const auto duration = live.engine.loadAudio(song);
    REQUIRE(duration.has_value());
    CHECK(*duration == Catch::Approx(kSeconds).margin(0.01));
    checkNotPlayed(live);
    CHECK(live.engine.projectDocument(dir / "p.json").at("assets").contains("audio"));
    live.engine.stopAudioInput();
    checkBack(live);
}

TEST_CASE("a song set aside does not follow into another project", "[audio][live-input][song]") {
    const Saved saved = savedProject("other");
    const Saved none = [] {
        Saved s;
        s.dir = freshDir("none");
        s.project = s.dir / "empty.json";
        Live live;
        REQUIRE(live.engine.saveProject(s.project).has_value());
        return s;
    }();
    for (const bool newProject : {true, false}) {
        INFO("new project " << newProject);
        Live live;
        REQUIRE(live.engine.loadProject(saved.project).has_value());
        live.openInput();
        if (newProject) {
            live.engine.newProject();
        } else {
            REQUIRE(live.engine.loadProject(none.project).has_value());
        }
        CHECK_FALSE(live.engine.songSetAside());
        CHECK(live.engine.audioClips().empty());
        live.engine.stopAudioInput();
        CHECK_FALSE(live.engine.hasAudio());
        CHECK_FALSE(live.engine.player()->hasSource());
    }
}

TEST_CASE("opening a live input keeps a song reference that did not resolve", "[audio][live-input][song]") {
    const Saved saved = savedProject("missing");
    fs::remove(saved.dir / "audio" / "song.wav");
    Live live;
    REQUIRE(live.engine.loadProject(saved.project).has_value());
    REQUIRE(live.engine.projectDocument(saved.project).at("assets").contains("audio"));
    live.openInput();
    CHECK(live.engine.projectDocument(saved.project).at("assets").contains("audio"));
}

TEST_CASE("what agents read says the project has a song that the live input sets aside", "[ai][live-input][song]") {
    const Saved saved = savedProject("told");
    Live live;
    REQUIRE(live.engine.loadProject(saved.project).has_value());
    ai::ToolRegistry registry;
    ai::registerEngineTools(registry);
    ai::ToolContext ctx{live.engine};
    ai::SnapshotStore snapshots;
    ctx.setSnapshots(&snapshots);
    live.openInput();
    for (const char* name : {"project.get_state", "sequence.get_state"}) {
        INFO(name);
        const ai::ToolResult result = registry.invoke(name, json::object(), ctx);
        REQUIRE(result.success);
        const json& r = name == std::string("sequence.get_state") ? result.value.at("audio") : result.value;
        CHECK(r.at("hasAudio") == false);
        REQUIRE(r.contains("songNotInUse"));
        CHECK(r.at("songNotInUse").at("file") == "song.wav");
        CHECK(r.at("songNotInUse").at("why") == "The project contains this song. It is not used while the live input is on.");
    }
    const json context = ai::ambientContext(live.engine);
    CHECK(context.at("hasAudio") == false);
    REQUIRE(context.contains("songNotInUse"));
    CHECK(context.at("songNotInUse").at("file") == "song.wav");
    live.engine.stopAudioInput();
    CHECK_FALSE(ai::ambientContext(live.engine).contains("songNotInUse"));
    CHECK_FALSE(registry.invoke("project.get_state", json::object(), ctx).value.contains("songNotInUse"));
}
