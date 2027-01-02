// ADR-3444: live input has no switch. A project with no song is driven by the inputs; a project with a song plays its
// song until an input is opened or a show is told to react to one; and a show puts everything back. Every device here is
// the synthetic capture backend and injected MIDI: no port, microphone or speaker is opened.

#include "ai/context.hpp"
#include "app/engine.hpp"
#include "app/live_mode.hpp"
#include "audio/audio_file.hpp"
#include "audio/synthetic_capture.hpp"
#include "core/time.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kRate = 48000;

struct Live {
    app::Engine engine{app::EngineMode::Live};
    FixedStepClock clock{60.0};
    app::AppSettings settings;
    std::vector<std::string> opened;
    audio::SyntheticCapture* device = nullptr;
    bool deviceMissing = false;
    bool refused = false;
    int saves = 0;
    std::optional<app::LiveShow> show;

    Live() {
        engine.control().setSystemMidi(false); // no port on this Mac is opened
        engine.control().setLiveMidi(true);    // ...but the engine is the live editor's
        engine.setAudioPlayer(std::make_unique<audio::AudioPlayer>(audio::AudioPlayer::Output::Pulled));
        app::LiveShow::Hooks hooks;
        hooks.openInput = [this](const std::string& name) -> Result<void> {
            if (deviceMissing) {
                return fail("no capture device matches '{}'", name);
            }
            opened.push_back(name);
            return openInput();
        };
        hooks.microphoneRefused = [this] { return refused; };
        hooks.saveSettings = [this] { ++saves; };
        show.emplace(engine, settings, std::move(hooks));
        settings.live.audioInput = "Interface";
    }
    Result<void> openInput() {
        audio::SyntheticCaptureConfig config;
        config.realtime = false;
        auto backend = std::make_unique<audio::SyntheticCapture>(config);
        device = backend.get();
        return engine.useAudioInputBackend(std::move(backend));
    }
    void frames(int n = 2) {
        for (int i = 0; i < n; ++i) {
            engine.update(engine.tick(clock));
        }
    }
    float signal(const char* name) {
        const auto id = engine.signals().find(name);
        REQUIRE(id.has_value());
        return engine.signals().value(*id);
    }
    bool wasOn = false;
    // One frame of the editor: its live input service, then the engine. Returns true when live input just turned on.
    bool editorFrame(bool performing = false, bool projecting = false) {
        const bool justOn = app::serviceLiveInput(engine, *show, performing, projecting, wasOn, settings.live.midiInput,
                                                  settings.live.smoothing);
        frames(1);
        return justOn;
    }
    bool stoppedAtStart() {
        // The playhead is the transport's: with an input open, Engine::positionSeconds() counts what was captured.
        return engine.transport().state() == app::TransportState::Stopped && engine.transport().positionSeconds() == 0.0;
    }
    void note() {
        engine.control().injectMidi(std::array<std::uint8_t, 3>{0x90, 60, 100});
        frames();
    }
};

fs::path freshDir(const std::string& name) {
    const fs::path dir = testsupport::processTempDir() / "live-without-switch" / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "audio");
    return dir;
}

// A saved project; with `song`, a 4 s tone in <project>/audio/.
fs::path savedProject(const std::string& name, bool song, bool madeLive = false) {
    const fs::path dir = freshDir(name);
    app::Engine engine{app::EngineMode::Offline};
    if (song) {
        std::vector<float> mono(4 * kRate);
        for (std::size_t i = 0; i < mono.size(); ++i) {
            mono[i] = 0.5f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 220.0 * static_cast<double>(i) / kRate));
        }
        const fs::path wav = dir / "audio" / "song.wav";
        REQUIRE(audio::AudioFile::fromInterleaved(std::move(mono), 1, kRate).writeWav(wav).has_value());
        REQUIRE(engine.loadAudio(wav).has_value());
    }
    if (madeLive) {
        REQUIRE(engine.applyProjectBlocks({{"sonic", {{"live", true}}}}).has_value());
    }
    REQUIRE(engine.saveProject(dir / "p.json").has_value());
    return dir / "p.json";
}

} // namespace

TEST_CASE("a project with no song is driven by MIDI and audio without being made live, and opens nothing",
          "[live][adr3444]") {
    Live live;
    REQUIRE(live.engine.loadProject(savedProject("no-song", false)).has_value());
    live.frames();
    CHECK(live.engine.liveSonic());
    CHECK(live.engine.liveSonicFromEdit()); // signals only
    CHECK_FALSE(live.engine.liveInputOn());
    CHECK_FALSE(live.engine.hasLiveInput());
    CHECK_FALSE(live.engine.isPlaying());
    CHECK(live.opened.empty());

    live.note();
    CHECK(live.signal("notes.active") == 1.0f);

    REQUIRE(live.openInput().has_value());
    float heard = 0.0f;
    for (int i = 0; i < 180 && heard <= 0.0f; ++i) {
        live.device->pump(6);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        live.frames(1);
        heard = live.signal("response.level");
    }
    CHECK(heard > 0.0f);
    CHECK_FALSE(live.engine.projectDirtyOnDemand(false));
}

TEST_CASE("a project with a song is not driven until an input is opened, and gets its song back",
          "[live][adr3444][song]") {
    Live live;
    REQUIRE(live.engine.loadProject(savedProject("song-input", true)).has_value());
    live.frames();
    CHECK_FALSE(live.engine.liveSonic());
    live.note();
    CHECK(live.signal("notes.active") == 0.0f);

    REQUIRE(live.openInput().has_value());
    live.frames();
    CHECK(live.engine.liveSonic());
    CHECK(live.engine.songSetAside());
    live.note();
    CHECK(live.signal("notes.active") == 1.0f);
    CHECK_FALSE(live.engine.projectDirtyOnDemand(false));

    live.engine.stopAudioInput(); // "(none)"
    live.frames();
    CHECK_FALSE(live.engine.liveSonic());
    CHECK(live.engine.hasAudio());
    CHECK_FALSE(live.engine.projectDirtyOnDemand(false));
}

TEST_CASE("what a song project's show reacts to: an opened input, then the answer remembered, then sonic.live",
          "[live][adr3444]") {
    Live live;
    const fs::path a = savedProject("answer-a", true);
    const fs::path b = savedProject("answer-b", true);
    const fs::path made = savedProject("answer-live", true, true);
    const fs::path none = savedProject("answer-none", false);

    REQUIRE(live.engine.loadProject(a).has_value());
    CHECK(live.show->songAnswer() == std::optional<bool>(false));
    live.show->answer(true);
    CHECK(live.saves == 1);
    CHECK(live.show->songAnswer() == std::optional<bool>(true));

    REQUIRE(live.engine.loadProject(b).has_value()); // per project
    CHECK(live.show->songAnswer() == std::optional<bool>(false));
    REQUIRE(live.engine.loadProject(made).has_value());
    CHECK(live.show->songAnswer() == std::optional<bool>(true));
    live.show->answer(false); // the answer outranks what the project was made for
    CHECK(live.show->songAnswer() == std::optional<bool>(false));

    live.show->personChoseMidiDevice(true); // a MIDI device picked in particular counts too
    CHECK(live.show->songAnswer() == std::optional<bool>(true));
    CHECK(live.engine.hasAudio()); // ...and the song is not silenced by it
    live.show->personChoseMidiDevice(false); // back to all inputs
    CHECK(live.show->songAnswer() == std::optional<bool>(false));
    REQUIRE(live.openInput().has_value()); // an input the person opened outranks both
    live.show->personOpenedInput(true);
    CHECK(live.show->songAnswer() == std::optional<bool>(true));

    REQUIRE(live.engine.loadProject(none).has_value());
    CHECK_FALSE(live.show->songAnswer().has_value());

    // ...and it is this machine's, in the settings file.
    const fs::path file = freshDir("answer-settings") / "settings.json";
    REQUIRE(live.settings.save(file).has_value());
    const auto again = app::AppSettings::load(file);
    REQUIRE(again.has_value());
    CHECK(again->live.reactsToInput == live.settings.live.reactsToInput);
}

TEST_CASE("a show on live input leaves a song project as it found it, and what is saved during it is the same",
          "[live][adr3444][song]") {
    Live live;
    const fs::path project = savedProject("show-input", true);
    REQUIRE(live.engine.loadProject(project).has_value());
    live.frames();
    const json before = live.engine.projectDocument(project);

    live.show->answer(true);
    live.show->service(true, false);
    live.frames();
    CHECK(live.opened == std::vector<std::string>{"Interface"});
    CHECK(live.engine.liveInputOn());
    CHECK(live.engine.songSetAside());
    CHECK(live.engine.isPlaying());
    live.note();
    CHECK(live.signal("notes.active") == 1.0f);
    CHECK(live.engine.projectDocument(project) == before);
    CHECK_FALSE(live.engine.projectDirtyOnDemand(false));

    live.show->service(false, false);
    live.frames();
    CHECK_FALSE(live.engine.hasLiveInput());
    CHECK_FALSE(live.engine.liveSonic());
    CHECK_FALSE(live.engine.isPlaying());
    CHECK(live.engine.hasAudio());
    CHECK(live.engine.projectDocument(project) == before);
    CHECK_FALSE(live.engine.projectDirtyOnDemand(false));
    // For rendering both and comparing them (AVGEN_KEEP_SHOW_PROJECT names a folder): the project as it was, and as
    // saved after the show.
    if (const char* keep = std::getenv("AVGEN_KEEP_SHOW_PROJECT")) {
        const fs::path out = keep;
        fs::remove_all(out);
        fs::create_directories(out);
        fs::copy(project.parent_path(), out, fs::copy_options::recursive);
        fs::copy_file(out / "p.json", out / "before.json");
        REQUIRE(live.engine.saveProject(project).has_value());
        fs::copy_file(project, out / "after.json");
    }
}

TEST_CASE("a show that reacts to the song closes an open input and reopens it afterwards", "[live][adr3444][song]") {
    Live live;
    REQUIRE(live.engine.loadProject(savedProject("show-song", true, true)).has_value());
    REQUIRE(live.openInput().has_value());
    live.frames();

    live.show->answer(false);
    live.show->service(true, false);
    live.frames();
    CHECK_FALSE(live.engine.hasLiveInput());
    CHECK_FALSE(live.engine.liveSonic());
    CHECK(live.engine.hasAudio());

    live.show->service(false, false);
    live.frames();
    CHECK(live.engine.hasLiveInput());
    CHECK(live.engine.liveSonic());
    CHECK(live.opened.size() == 1);
}

TEST_CASE("opening a live project never starts the transport", "[live][adr3389]") {
    Live live;
    const fs::path plain = savedProject("open-plain", false);
    const fs::path first = savedProject("open-live-a", false, true);
    const fs::path second = savedProject("open-live-b", false, true);

    REQUIRE(live.engine.loadProject(plain).has_value());
    CHECK_FALSE(live.editorFrame());
    CHECK(live.stoppedAtStart());

    REQUIRE(live.engine.loadProject(first).has_value()); // after a project that is not live
    CHECK(live.editorFrame()); // live input turns on: the caller opens the saved input
    live.editorFrame();
    CHECK(live.engine.liveSonic());
    CHECK(live.engine.control().map().midiEnabled);
    CHECK(live.engine.liveSonicSmoothing() == live.settings.live.smoothing);
    CHECK(live.stoppedAtStart());

    REQUIRE(live.engine.loadProject(second).has_value()); // after a live one
    live.editorFrame();
    live.editorFrame();
    CHECK(live.stoppedAtStart());

    // A live project left playing does not hand its playhead to the next one.
    REQUIRE(live.engine.play().has_value());
    live.frames(5);
    REQUIRE(live.engine.loadProject(first).has_value());
    live.editorFrame();
    CHECK(live.stoppedAtStart());

    live.engine.newProject();
    live.editorFrame();
    CHECK(live.stoppedAtStart());
}

TEST_CASE("--live turns live input on without starting the transport", "[live][adr3389]") {
    Live live;
    live.engine.setLiveForced(true);
    REQUIRE(live.engine.loadProject(savedProject("forced", false)).has_value());
    REQUIRE(live.engine.setLiveSonic(true).has_value());
    CHECK(live.editorFrame());
    CHECK(live.stoppedAtStart());
}

TEST_CASE("the inputs of a stopped live project still reach the signals", "[live][adr3389]") {
    Live live;
    REQUIRE(live.engine.loadProject(savedProject("stopped-signals", false, true)).has_value());
    live.editorFrame();
    live.note();
    CHECK(live.signal("notes.active") == 1.0f);
    REQUIRE(live.openInput().has_value());
    float heard = 0.0f;
    for (int i = 0; i < 180 && heard <= 0.0f; ++i) {
        live.device->pump(6);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        live.editorFrame();
        heard = live.signal("response.level");
    }
    CHECK(heard > 0.0f);
    CHECK(live.stoppedAtStart());
}

TEST_CASE("the playhead of a stopped project is still while an input is heard", "[live][adr3389]") {
    Live live;
    REQUIRE(live.engine.loadProject(savedProject("still-playhead", false, true)).has_value());
    REQUIRE(live.openInput().has_value());
    for (int i = 0; i < 60 && live.engine.positionSeconds() <= 0.0; ++i) {
        live.device->pump(6);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        live.editorFrame();
    }
    REQUIRE(live.engine.positionSeconds() > 0.0); // the sound moves on
    CHECK(live.engine.playheadSeconds() == 0.0);
    CHECK(ai::ambientContext(live.engine).at("positionSeconds") == 0.0); // what the assistant is told

    REQUIRE(live.engine.play().has_value());
    live.frames(30);
    CHECK(live.engine.playheadSeconds() > 0.3);
    CHECK(ai::ambientContext(live.engine).at("positionSeconds") == live.engine.playheadSeconds());
}

TEST_CASE("--play starts a project with or without audio, and only when asked", "[live][adr3389]") {
    Live live;
    REQUIRE(live.engine.loadProject(savedProject("launch", false, true)).has_value());
    app::playOnLaunch(live.engine, false);
    CHECK(live.stoppedAtStart());
    app::playOnLaunch(live.engine, true);
    CHECK(live.engine.isPlaying());
}

TEST_CASE("Go live and Start projection play; opening another project in a show does not", "[live][adr3389]") {
    Live live;
    const fs::path first = savedProject("show-a", false, true);
    const fs::path second = savedProject("show-b", false, true);
    REQUIRE(live.engine.loadProject(first).has_value());
    live.editorFrame();
    CHECK(live.stoppedAtStart());

    live.editorFrame(true); // Go live
    CHECK(live.engine.isPlaying());

    REQUIRE(live.engine.loadProject(second).has_value());
    live.editorFrame(true);
    CHECK(live.stoppedAtStart());

    live.editorFrame(); // out of the show
    CHECK(live.stoppedAtStart());
    app::playOnStartProjection(live.engine); // Start projection of a live project
    CHECK(live.engine.isPlaying());
    live.engine.stop();
    live.editorFrame(false, true); // ...and of one with no song, through the show
    CHECK(live.engine.isPlaying());

    REQUIRE(live.engine.loadProject(first).has_value()); // opened while projecting
    live.editorFrame(false, true);
    CHECK(live.stoppedAtStart());
}

TEST_CASE("Start projection leaves a project that is not live to its own transport", "[live][adr3389]") {
    Live live;
    REQUIRE(live.engine.loadProject(savedProject("projected-song", true)).has_value());
    app::playOnStartProjection(live.engine);
    CHECK(live.stoppedAtStart());
}

TEST_CASE("a set-list switch keeps playing only when the picture was moving", "[live][adr3389]") {
    Live live;
    const fs::path first = savedProject("set-a", false, true);
    const fs::path second = savedProject("set-b", false, true);
    REQUIRE(live.engine.loadProject(first).has_value());
    CHECK_FALSE(app::switchKeepsPlaying(live.engine, false));
    CHECK(app::switchKeepsPlaying(live.engine, true)); // projecting

    REQUIRE(live.engine.play().has_value());
    CHECK(app::switchKeepsPlaying(live.engine, false));
    std::optional<fs::path> resume = second;
    REQUIRE(live.engine.loadProject(second).has_value());
    CHECK(live.stoppedAtStart());
    app::resumeAfterSwitch(live.engine, resume, true);
    CHECK(live.engine.isPlaying());
    CHECK_FALSE(resume.has_value());

    resume = first; // the open failed: spent, and nothing starts
    live.engine.stop();
    app::resumeAfterSwitch(live.engine, resume, false);
    CHECK_FALSE(live.engine.isPlaying());
    CHECK_FALSE(resume.has_value());
}

TEST_CASE("projecting a project with no song opens the saved inputs; a song project is left alone",
          "[live][adr3444]") {
    Live live;
    REQUIRE(live.engine.loadProject(savedProject("project-song", true)).has_value());
    live.show->service(false, true);
    CHECK_FALSE(live.show->active());
    CHECK(live.opened.empty());

    REQUIRE(live.engine.loadProject(savedProject("project-none", false)).has_value());
    live.show->service(false, true);
    CHECK(live.show->active());
    CHECK(live.opened == std::vector<std::string>{"Interface"});
    CHECK_FALSE(live.engine.isPlaying()); // ADR-3389: opened while projecting, not started by the person
    live.show->service(false, false);
    live.show->service(false, true); // Start projection
    CHECK(live.engine.isPlaying());
    live.show->service(false, false);
    CHECK_FALSE(live.engine.hasLiveInput());
    CHECK_FALSE(live.engine.isPlaying());
}

TEST_CASE("a show starts without its audio input, says why, and MIDI still plays it", "[live][adr3444]") {
    Live live;
    live.deviceMissing = true;
    REQUIRE(live.engine.loadProject(savedProject("missing", false)).has_value());
    live.show->service(true, false);
    CHECK(live.show->active());
    CHECK(live.show->problem().find("could not be opened") != std::string::npos);
    CHECK(live.engine.isPlaying());
    live.note();
    CHECK(live.signal("notes.active") == 1.0f);
    live.show->service(false, false);
    CHECK(live.show->problem().empty());

    live.deviceMissing = false;
    live.refused = true;
    live.show->service(true, false);
    CHECK(live.show->problem().find("Microphone") != std::string::npos);
}

TEST_CASE("a set list switched mid-show takes the next project's own answer, and ends where it began",
          "[live][adr3444][song]") {
    Live live;
    const fs::path song = savedProject("set-song", true);
    const fs::path none = savedProject("set-none", false);
    const fs::path made = savedProject("set-live", true, true);
    REQUIRE(live.engine.loadProject(none).has_value());
    live.show->service(true, false);
    live.frames();
    CHECK(live.engine.liveInputOn());
    CHECK(live.engine.hasLiveInput());

    REQUIRE(live.engine.loadProject(song).has_value()); // nothing asked, nothing remembered: the song
    live.show->service(true, false);
    live.frames();
    CHECK_FALSE(live.engine.hasLiveInput());
    CHECK_FALSE(live.engine.liveSonic());
    CHECK(live.engine.hasAudio());

    REQUIRE(live.engine.loadProject(made).has_value()); // made to be played: the live input
    live.show->service(true, false);
    live.frames();
    CHECK(live.engine.hasLiveInput());
    CHECK(live.engine.liveInputOn());
    CHECK(live.engine.songSetAside());

    live.show->service(false, false);
    live.frames();
    CHECK_FALSE(live.engine.hasLiveInput());
    CHECK_FALSE(live.engine.projectDirtyOnDemand(false));
}

TEST_CASE("The audio input is called by its name, and by its id only where no name is known", "[live][audio]") {
    Live rig;
    CHECK(app::liveInputName(rig.engine, "BlackHole2ch_UID") == "BlackHole2ch_UID"); // none open
    REQUIRE(rig.openInput().has_value());
    REQUIRE_FALSE(rig.engine.audioInput()->deviceName().empty());
    CHECK(app::liveInputName(rig.engine, "BlackHole2ch_UID") == rig.engine.audioInput()->deviceName());
}
