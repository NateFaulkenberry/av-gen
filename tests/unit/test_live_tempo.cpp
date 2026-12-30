// ADR-3359: while live, the beat clock is a MIDI clock that has a tempo, and otherwise the transport's tempo. No
// detection from the input. No device is opened: MIDI bytes are injected and the audio input is synthetic.
#include "app/control_hub.hpp"
#include "app/engine.hpp"
#include "app/settings.hpp"
#include "audio/tempo_metadata.hpp"
#include "control/control_map.hpp"
#include "control/midi_clock.hpp"
#include "support/temp_dir.hpp"
#include "support/tagged_wav.hpp"
#include "audio/audio_player.hpp"
#include "audio/synthetic_capture.hpp"
#include "core/time.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <algorithm>
#include <thread>
#include <vector>

using namespace avgen;
using Catch::Approx;

namespace {

// 60 frames a second, so one MIDI clock a frame is exactly 150 BPM.
struct LiveRig {
    app::Engine engine{app::EngineMode::Live};
    FixedStepClock clock{60.0};
    double time = 0.0;
    double lastBeatAt = -1.0;
    std::vector<double> beats; // the instants of beat.pulse

    LiveRig() {
        engine.setLiveControl(false);
        engine.setKeepFrameEvents(true);
        REQUIRE(engine.applyProjectBlocks({{"sonic", {{"live", true}}}}).has_value());
        REQUIRE(engine.projectIsLive());
    }
    float value(const char* name) {
        const auto id = engine.signals().find(name);
        REQUIRE(id.has_value());
        return engine.signals().value(*id);
    }
    bool event(const char* name) {
        const auto id = engine.signals().find(name);
        REQUIRE(id.has_value());
        return *id < engine.frameEvents().size() && engine.frameEvents()[*id] != 0.0f; // kept past the frame's end
    }
    void midi(std::uint8_t status) { engine.control().injectMidi(std::array<std::uint8_t, 1>{status}); }
    void frame() {
        const FrameTime t = engine.tick(clock);
        engine.update(t);
        time = t.renderTime;
        if (event("beat.pulse")) {
            beats.push_back(time);
        }
    }
    void run(double seconds, bool clocks = false) {
        for (int i = 0, n = static_cast<int>(std::lround(seconds * 60.0)); i < n; ++i) {
            if (clocks) {
                midi(0xF8);
            }
            frame();
        }
    }
    // Every gap between pulses from `from` on lies in [lo, hi] seconds: no double beat, none lost.
    void checkGaps(double from, double lo, double hi) const {
        for (std::size_t i = 1; i < beats.size(); ++i) {
            if (beats[i - 1] < from) {
                continue;
            }
            INFO("pulses at " << beats[i - 1] << " and " << beats[i]);
            CHECK(beats[i] - beats[i - 1] >= lo - 1e-6);
            CHECK(beats[i] - beats[i - 1] <= hi + 1e-6);
        }
    }
};

} // namespace

TEST_CASE("live tempo: with no clock and nothing set, the beat runs at 120 and says it is the transport's",
          "[live-tempo][adr3359]") {
    LiveRig rig;
    rig.run(3.0);
    CHECK(rig.value("beat.bpm") == Approx(120.0f));
    CHECK(rig.value("beat.source") == 3.0f);
    CHECK(rig.engine.resolvedTempo().second == Approx(120.0));
    CHECK(rig.engine.tempo().available);
    REQUIRE(rig.beats.size() >= 6);
    rig.checkGaps(0.0, 0.5 - 1.0 / 60.0, 0.5 + 1.0 / 60.0);
    CHECK(rig.beats.front() < 0.05); // beat 1 is the start
}

TEST_CASE("live tempo: the transport's tempo drives the beat and is saved with the project", "[live-tempo][adr3359]") {
    LiveRig rig;
    rig.engine.setTempoOverride(90.0);
    rig.run(3.0);
    CHECK(rig.value("beat.bpm") == Approx(90.0f));
    rig.checkGaps(0.0, 2.0 / 3.0 - 1.0 / 60.0, 2.0 / 3.0 + 1.0 / 60.0);
    const auto dir = std::filesystem::temp_directory_path() / "avgen_live_tempo";
    std::filesystem::create_directories(dir);
    const auto file = dir / "live.json";
    REQUIRE(rig.engine.saveProject(file).has_value());
    LiveRig other;
    other.engine.setLiveControl(false);
    REQUIRE(other.engine.loadProject(file).has_value());
    other.run(0.2);
    CHECK(other.value("beat.bpm") == Approx(90.0f));
    std::filesystem::remove_all(dir);
}

TEST_CASE("live tempo: the live input is not listened to for tempo", "[live-tempo][adr3359]") {
    LiveRig rig;
    rig.engine.setTempoOverride(90.0);
    audio::SyntheticCaptureConfig config; // a click every 0.5 s: detection would say 120
    config.realtime = false;
    config.channels = 1;
    config.blockFrames = 400; // two blocks a frame: the input keeps time with the frames
    auto backend = std::make_unique<audio::SyntheticCapture>(config);
    audio::SyntheticCapture* device = backend.get();
    REQUIRE(rig.engine.useAudioInputBackend(std::move(backend)).has_value());
    float onsets = 0.0f;
    for (int i = 0; i < 600; ++i) {
        device->pump(2);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        rig.frame();
        onsets += rig.event("audio.onset") ? 1.0f : 0.0f;
        CHECK(rig.value("beat.bpm") == Approx(90.0f));
    }
    CHECK(onsets >= 8.0f); // sound reactions are untouched
    CHECK(rig.value("audio.tempo") == Approx(90.0f));
    CHECK(rig.value("audio.tempoConfidence") == Approx(1.0f));
    CHECK(rig.value("audio.beatPhase") == Approx(rig.value("beat.phase")));
    rig.checkGaps(1.0, 2.0 / 3.0 - 1.0 / 60.0, 2.0 / 3.0 + 1.0 / 60.0);
    rig.engine.stopAudioInput();
}

TEST_CASE("live tempo: a MIDI clock takes over and hands back with no jump and no double beat",
          "[live-tempo][adr3359]") {
    LiveRig rig;
    rig.engine.setTempoOverride(100.0);
    rig.run(2.2);
    // The clock appears mid-beat, with no Start. Nothing needs choosing: tempoSource is its default.
    float before = rig.value("beat.count");
    rig.run(4.0, true);
    CHECK(rig.value("beat.bpm") == Approx(150.0f));
    CHECK(rig.value("beat.source") == 1.0f);
    CHECK(rig.value("beat.count") >= before + 9.0f); // the count goes on from where it was
    rig.checkGaps(2.2, 0.25, 0.65);
    // The cable is pulled.
    before = rig.value("beat.count");
    const double pulled = rig.time;
    rig.run(3.0);
    CHECK(rig.value("beat.bpm") == Approx(100.0f));
    CHECK(rig.value("beat.source") == 3.0f);
    CHECK(rig.value("beat.count") >= before + 3.0f);
    CHECK(rig.value("beat.count") <= before + 6.0f);
    rig.checkGaps(pulled - 1.0, 0.3, 0.9);
}

TEST_CASE("live tempo: MIDI Start is beat 1, and a Stop with the clock still running keeps its tempo",
          "[live-tempo][adr3359]") {
    LiveRig rig;
    rig.engine.setTempoOverride(100.0);
    rig.run(2.0, true);
    rig.midi(0xFA);
    rig.run(1.0 / 60.0, true);
    CHECK(rig.value("beat.count") == 0.0f);
    CHECK(rig.event("beat.pulse"));
    rig.run(1.0, true);
    rig.midi(0xFC);
    rig.run(2.0, true);
    CHECK(rig.value("beat.bpm") == Approx(150.0f));
    CHECK(rig.value("beat.source") == 1.0f);
}

TEST_CASE("live tempo: the tempo a file carries is not used while live", "[live-tempo][adr3359]") {
    const auto dir = testsupport::processTempDir() / "live-tempo-tag";
    std::filesystem::create_directories(dir);
    const auto tagged = testsupport::writeClickWav(dir / "tagged.wav", 128.0, 4.0, "128");
    LiveRig rig;
    rig.engine.useSilentOutputForTest(); // no output device for the file
    REQUIRE(rig.engine.loadAudio(tagged).has_value());
    audio::SyntheticCaptureConfig config;
    config.realtime = false;
    REQUIRE(rig.engine.useAudioInputBackend(std::make_unique<audio::SyntheticCapture>(config)).has_value());
    REQUIRE(rig.engine.liveTempo());
    rig.run(0.5);
    CHECK_FALSE(rig.engine.embeddedTempo().available); // ADR-3375: the song is set aside, and its tag with it
    CHECK(rig.value("beat.bpm") == Approx(120.0f));
    CHECK(rig.engine.tempo().source == audio::TempoProvenance::TransportDefault);
    rig.engine.stopAudioInput();
    CHECK(rig.engine.embeddedTempo().available); // the song is back, and still says 128
    std::filesystem::remove_all(dir);
}

TEST_CASE("live tempo: taps give the tempo and the first of them is beat 1", "[live-tempo][adr3359]") {
    LiveRig rig;
    rig.run(1.3); // somewhere inside beat 3
    REQUIRE(static_cast<int>(rig.value("beat.count")) % 4 != 0);
    rig.engine.tapTempoAt(10.0);
    rig.run(1.0 / 60.0);
    CHECK(static_cast<int>(rig.value("beat.count")) % 4 == 0);
    CHECK(rig.value("beat.phase") < 0.05f);
    CHECK(rig.event("beat.pulse"));
    const int first = static_cast<int>(rig.value("beat.count"));
    CHECK_FALSE(rig.engine.tempoOverride().available); // one tap is no tempo
    rig.run(0.4 - 1.0 / 60.0);
    rig.engine.tapTempoAt(10.4);
    rig.run(0.4);
    rig.engine.tapTempoAt(10.8);
    rig.run(1.0 / 60.0);
    CHECK(rig.engine.tempoOverride().bpm == Approx(150.0));
    CHECK(static_cast<int>(rig.value("beat.count")) == first + 2);
    CHECK(rig.value("beat.phase") < 0.05f);
    rig.checkGaps(rig.time - 0.5, 0.3, 0.6);
    // After a long wait the next tap starts over: the tempo stays until there are two.
    rig.run(0.7);
    rig.engine.tapTempoAt(20.0);
    rig.run(1.0 / 60.0);
    CHECK(static_cast<int>(rig.value("beat.count")) % 4 == 0);
    CHECK(rig.engine.tempoOverride().bpm == Approx(150.0));
}

TEST_CASE("live tempo: Beat 1 now moves the bar to this instant and never beats twice", "[live-tempo][adr3359]") {
    LiveRig rig;
    rig.run(1.3);
    rig.engine.beatOneNow();
    rig.run(1.0 / 60.0);
    CHECK(static_cast<int>(rig.value("beat.count")) % 4 == 0);
    CHECK(rig.value("beat.phase") < 0.05f);
    CHECK(rig.event("beat.pulse"));
    const double marked = rig.time;
    rig.run(2.0);
    rig.checkGaps(marked, 0.5 - 1.0 / 60.0, 0.5 + 1.0 / 60.0);
    // Pressed just after a beat: that beat was it.
    const std::size_t heard = rig.beats.size();
    while (rig.beats.size() == heard) {
        rig.frame();
    }
    rig.run(0.1);
    const std::size_t before = rig.beats.size();
    rig.engine.beatOneNow();
    rig.run(1.0 / 60.0);
    CHECK(rig.beats.size() == before);
    CHECK(static_cast<int>(rig.value("beat.count")) % 4 == 0);
    rig.run(0.55);
    CHECK(rig.beats.size() == before + 1);
}

TEST_CASE("live tempo: on a MIDI clock, Beat 1 now moves by whole beats and Tap does nothing",
          "[live-tempo][adr3359]") {
    LiveRig rig;
    rig.run(1.0, true);
    rig.run(1.3, true);
    REQUIRE(rig.engine.clockDrivesLiveTempo());
    while (static_cast<int>(rig.value("beat.count")) % 4 != 2) {
        rig.run(1.0 / 60.0, true);
    }
    rig.engine.tapTempoAt(10.0);
    rig.engine.tapTempoAt(10.5);
    CHECK_FALSE(rig.engine.tempoOverride().available);
    const float phase = rig.value("beat.phase");
    rig.engine.beatOneNow();
    rig.run(1.0 / 60.0, true);
    CHECK(static_cast<int>(rig.value("beat.count")) % 4 == 0);
    // one clock further on, as without the press
    CHECK(std::fmod(rig.value("beat.phase") - phase + 1.0f, 1.0f) == Approx(1.0f / 24.0f).margin(0.02));
    const double marked = rig.time;
    rig.run(2.0, true);
    rig.checkGaps(marked, 0.35, 0.45);
}

TEST_CASE("live tempo: neither mark does anything when the tempo is not live", "[live-tempo][adr3359]") {
    app::Engine engine{app::EngineMode::Offline};
    REQUIRE_FALSE(engine.liveTempo());
    engine.tapTempoAt(10.0);
    engine.tapTempoAt(10.5);
    engine.beatOneNow();
    CHECK_FALSE(engine.tempoOverride().available);
}

TEST_CASE("live tempo: Tap and Beat 1 on pads", "[live-tempo][midi][adr3359]") {
    LiveRig rig;
    control::ControlMap& map = rig.engine.control().map();
    for (const auto& [note, action] : {std::pair{36, control::MidiAction::TapTempo},
                                       std::pair{37, control::MidiAction::BeatOne}}) {
        control::MidiBinding b;
        b.kind = control::MidiBindKind::Note;
        b.number = note;
        b.target.action = action;
        b.id = "a" + std::to_string(note);
        map.midi.push_back(b);
    }
    rig.engine.control().mappingsChanged();
    const auto press = [&](std::uint8_t note) {
        rig.engine.control().injectMidi(std::array<std::uint8_t, 6>{0x90, note, 100, 0x80, note, 0});
        rig.frame();
    };
    rig.run(1.3);
    press(37);
    CHECK(static_cast<int>(rig.value("beat.count")) % 4 == 0);
    // The tempo is the time between the taps as they happened: a busy machine sleeps for longer than asked.
    const auto now = [&] { return rig.engine.control().clockSeconds(); };
    const double beforeFirst = now();
    press(36);
    const double afterFirst = now();
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    const double beforeSecond = now();
    press(36);
    const double afterSecond = now();
    REQUIRE(rig.engine.tempoOverride().available);
    CHECK(rig.engine.tempoOverride().bpm >= 60.0 / (afterSecond - beforeFirst) - 0.1);
    CHECK(rig.engine.tempoOverride().bpm <= 60.0 / (beforeSecond - afterFirst) + 0.1);
    CHECK(control::midiActionFromName("tempo.tap") == control::MidiAction::TapTempo);
    CHECK(control::midiActionFromName("tempo.beat-one") == control::MidiAction::BeatOne);
}

TEST_CASE("song position: parsed across packets, a clock byte inside it, and the tracker moves there",
          "[midi][clock][adr3359]") {
    control::MidiParserState state;
    std::vector<control::MidiMessage> out;
    const std::array<std::uint8_t, 2> head{0xF2, 0x12};
    control::parseMidiBytes(head, state, out);
    CHECK(out.empty());
    const std::array<std::uint8_t, 3> tail{0xF8, 0x01, 0x05}; // a clock between the two, then a stray byte
    control::parseMidiBytes(tail, state, out);
    REQUIRE(out.size() == 2);
    CHECK(out[0].kind == control::MidiKind::Clock);
    CHECK(out[1].kind == control::MidiKind::SongPosition);
    CHECK(out[1].value14 == 146);

    control::MidiClockTracker tracker;
    control::MidiMessage m;
    m.kind = control::MidiKind::SongPosition;
    m.value14 = 18; // 4 beats and a half
    tracker.feed(m, 1'000'000);
    m.kind = control::MidiKind::Continue;
    tracker.feed(m, 1'000'000);
    m.kind = control::MidiKind::Clock;
    tracker.feed(m, 2'000'000);
    CHECK(tracker.position() == Approx(4.5));
    CHECK(tracker.beatCount() == 4u);
    CHECK(tracker.relocations() == 1u);
}

TEST_CASE("live tempo: song position and Continue put the bar where the sender is", "[live-tempo][adr3359]") {
    LiveRig rig;
    rig.run(1.0, true);
    rig.midi(0xFC);
    rig.run(0.2, true);
    rig.engine.control().injectMidi(std::array<std::uint8_t, 3>{0xF2, 40, 0}); // beat 10
    rig.midi(0xFB);
    rig.run(1.0 / 60.0, true);
    CHECK(rig.value("beat.count") == 10.0f);
    CHECK(rig.value("beat.phase") < 0.05f);
}

TEST_CASE("live tempo: one device's clock is followed, the first to send or the chosen one",
          "[live-tempo][midi][adr3359]") {
    LiveRig rig;
    int frame = 0;
    bool a = true;
    // "a" sends a clock every frame (150 BPM), "b" every other frame (75 BPM).
    const auto run = [&](double seconds) {
        for (int i = 0, n = static_cast<int>(std::lround(seconds * 60.0)); i < n; ++i, ++frame) {
            if (a) {
                rig.engine.control().injectMidi(std::array<std::uint8_t, 1>{0xF8}, "a");
            }
            if (frame % 2 == 0) {
                rig.engine.control().injectMidi(std::array<std::uint8_t, 1>{0xF8}, "b");
            }
            rig.frame();
        }
    };
    run(2.0);
    CHECK(rig.value("beat.bpm") == Approx(150.0f).margin(1.0));
    rig.engine.control().setClockDevice("inject:b");
    run(3.0);
    CHECK(rig.value("beat.bpm") == Approx(75.0f).margin(1.0));
    rig.engine.control().setClockDevice("not here");
    run(1.5);
    CHECK(rig.value("beat.bpm") == Approx(120.0f));
    CHECK(rig.value("beat.source") == 3.0f);
    rig.engine.control().setClockDevice("");
    run(2.0);
    CHECK(rig.value("beat.bpm") == Approx(150.0f).margin(1.0));
    a = false; // the one held goes quiet: the other is taken
    run(3.0);
    CHECK(rig.value("beat.bpm") == Approx(75.0f).margin(1.0));
    a = true;
    rig.engine.control().setClockDevice("");
    rig.engine.control().setDisabledDevices({"inject:a"});
    run(3.0);
    CHECK(rig.value("beat.bpm") == Approx(75.0f).margin(1.0));
}

TEST_CASE("the clock device is this machine's setting", "[settings][midi][adr3359]") {
    app::AppSettings settings;
    settings.live.midiClockDevice = "42";
    const auto loaded = app::AppSettings::fromJson(settings.toJson());
    REQUIRE(loaded.has_value());
    CHECK(loaded->live.midiClockDevice == "42");
    const auto plain = app::AppSettings::fromJson(app::AppSettings{}.toJson());
    REQUIRE(plain.has_value());
    CHECK(plain->live.midiClockDevice.empty());
}

TEST_CASE("MIDI Start, Stop, Continue and song position play a project that asks for it", "[midi][transport][adr3359]") {
    const auto dir = testsupport::processTempDir() / "midi-transport";
    std::filesystem::create_directories(dir);
    app::Engine engine{app::EngineMode::Live};
    engine.useSilentOutputForTest();
    engine.setLiveControl(false);
    REQUIRE(engine.loadAudio(testsupport::writeClickWav(dir / "song.wav", 120.0, 20.0, "")).has_value());
    engine.setTempoOverride(120.0);
    FixedStepClock clock{60.0};
    const auto send = [&](std::initializer_list<std::uint8_t> bytes) {
        engine.control().injectMidi(std::vector<std::uint8_t>(bytes));
        engine.update(engine.tick(clock));
        std::array<float, 2 * 735> heard{}; // a frame of the file's sound, taken as a device would
        engine.player()->pull(heard);
    };
    engine.seekSeconds(5.0);
    send({0xFA}); // off unless the project asks
    CHECK_FALSE(engine.isPlaying());
    CHECK(engine.positionSeconds() == Approx(5.0));

    engine.control().map().midiTransport = true;
    send({0xFA});
    CHECK(engine.isPlaying());
    CHECK(engine.positionSeconds() < 0.1);
    for (int i = 0; i < 60; ++i) {
        send({});
    }
    send({0xFC});
    CHECK_FALSE(engine.isPlaying());
    const double stopped = engine.positionSeconds();
    CHECK(stopped > 0.8);
    send({0xFB});
    CHECK(engine.isPlaying());
    CHECK(engine.positionSeconds() == Approx(stopped).margin(0.1));
    send({0xFC});
    send({0xF2, 16, 0}); // four beats in
    CHECK(engine.positionSeconds() == Approx(2.0).margin(0.05));
    CHECK_FALSE(engine.isPlaying());

    control::ControlMap map;
    CHECK_FALSE(map.toJson().contains("midi"));
    map.midiTransport = true;
    const auto back = control::ControlMap::fromJson(map.toJson());
    REQUIRE(back.has_value());
    CHECK(back->midiTransport);
    std::filesystem::remove_all(dir);
}

TEST_CASE("live tempo: while an agent works apart a pad's Tap is held back and Beat 1 still works",
          "[live-tempo][midi][adr3359]") {
    LiveRig rig;
    control::ControlMap& map = rig.engine.control().map();
    for (const auto& [note, action] : {std::pair{36, control::MidiAction::TapTempo},
                                       std::pair{37, control::MidiAction::BeatOne}}) {
        control::MidiBinding b;
        b.kind = control::MidiBindKind::Note;
        b.number = note;
        b.target.action = action;
        b.id = "a" + std::to_string(note);
        map.midi.push_back(b);
    }
    rig.engine.control().mappingsChanged();
    const auto press = [&](std::uint8_t note) {
        rig.engine.control().injectMidi(std::array<std::uint8_t, 6>{0x90, note, 100, 0x80, note, 0});
        rig.frame();
    };
    rig.engine.setAgentWriter(true);
    REQUIRE(rig.engine.playingApart());
    rig.run(1.3);
    const auto held = rig.engine.heldBack();
    press(36);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    press(36);
    CHECK_FALSE(rig.engine.tempoOverride().available);
    CHECK(rig.engine.heldBack() > held);
    REQUIRE(static_cast<int>(rig.value("beat.count")) % 4 != 0);
    press(37);
    CHECK(static_cast<int>(rig.value("beat.count")) % 4 == 0);
}

TEST_CASE("MIDI Start is held back while an agent works apart", "[midi][transport][adr3359]") {
    const auto dir = testsupport::processTempDir() / "midi-transport-apart";
    std::filesystem::create_directories(dir);
    app::Engine engine{app::EngineMode::Live};
    engine.useSilentOutputForTest();
    engine.setLiveControl(false);
    REQUIRE(engine.loadAudio(testsupport::writeClickWav(dir / "song.wav", 120.0, 20.0, "")).has_value());
    engine.control().map().midiTransport = true;
    engine.setAgentWriter(true);
    REQUIRE(engine.playingApart());
    FixedStepClock clock{60.0};
    const auto held = engine.heldBack();
    engine.control().injectMidi(std::vector<std::uint8_t>{0xFA});
    engine.update(engine.tick(clock));
    CHECK_FALSE(engine.isPlaying());
    CHECK(engine.heldBack() > held);
    std::filesystem::remove_all(dir);
}

TEST_CASE("live tempo: in automatic mode an unplugged clock device is let go at once", "[live-tempo][midi][adr3359]") {
    LiveRig rig;
    const auto from = [&](const char* source, std::uint8_t status) {
        rig.engine.control().injectMidi(std::array<std::uint8_t, 1>{status}, source);
    };
    for (int i = 0; i < 78; ++i) {
        from("a", 0xF8);
        from("b", 0xF8);
        rig.frame();
    }
    REQUIRE(rig.value("beat.count") != 0.0f);
    // "a" is pulled out; "b" starts its song straight away, well inside the half second a quiet device is waited for.
    rig.engine.control().injectMidiRemoval("a");
    rig.frame();
    from("b", 0xFA);
    from("b", 0xF8);
    rig.frame();
    CHECK(rig.value("beat.count") == 0.0f);
}

// ADR-3370 releases a source the system stops listing and connects it again when it is back.
TEST_CASE("live tempo: the chosen clock device is followed again once it is back", "[live-tempo][midi][adr3359]") {
    LiveRig rig;
    const auto clocks = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            rig.engine.control().injectMidi(std::array<std::uint8_t, 1>{0xF8}, "desk");
            rig.frame();
        }
    };
    rig.engine.control().setClockDevice("inject:desk");
    clocks(120);
    CHECK(rig.value("beat.source") == 1.0f);
    rig.engine.control().injectMidiRemoval("desk");
    rig.run(1.0);
    CHECK(rig.value("beat.source") == 3.0f);
    clocks(120);
    CHECK(rig.value("beat.source") == 1.0f);
    CHECK(rig.value("beat.bpm") == Approx(150.0f).margin(1.0));
}

TEST_CASE("a source released with its pedal down leaves no pedal behind when it is back", "[midi][pedal][adr3359]") {
    LiveRig rig;
    control::MidiBinding gate;
    gate.kind = control::MidiBindKind::Note;
    gate.number = -1;
    gate.id = "m-gate";
    gate.target.signal = "gate";
    rig.engine.control().map().midi.push_back(gate);
    rig.engine.control().mappingsChanged();
    const auto send = [&](std::uint8_t status, std::uint8_t one, std::uint8_t two) {
        rig.engine.control().injectMidi(std::array<std::uint8_t, 3>{status, one, two}, "keys");
        rig.frame();
    };
    const auto held = [&] { return rig.engine.controlSource().value("gate") > 0.0f; };
    send(0xB0, 64, 127);
    send(0x90, 40, 100);
    send(0x80, 40, 0);
    REQUIRE(held()); // the pedal has it
    rig.engine.control().injectMidiRemoval("keys");
    rig.frame();
    CHECK_FALSE(held());
    send(0x90, 41, 100);
    send(0x80, 41, 0);
    CHECK_FALSE(held());
}

TEST_CASE("MIDI Start never moves a live project", "[midi][transport][adr3359]") {
    LiveRig rig;
    rig.engine.control().map().midiTransport = true;
    rig.midi(0xFA);
    rig.run(0.2);
    CHECK_FALSE(rig.engine.isPlaying());
}
