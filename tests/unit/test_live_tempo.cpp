// ADR-3359: while live, the beat clock is a MIDI clock that has a tempo, and otherwise the transport's tempo. No
// detection from the input. No device is opened: MIDI bytes are injected and the audio input is synthetic.
#include "app/engine.hpp"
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

TEST_CASE("live tempo: a jittering clock does not make the shown tempo flicker", "[live-tempo][adr3359]") {
    LiveRig rig;
    // 150 BPM with each clock up to one frame early or late.
    const std::array<int, 8> ticks{1, 1, 2, 0, 1, 0, 2, 1};
    for (int i = 0; i < 480; ++i) {
        for (int k = 0; k < ticks[static_cast<std::size_t>(i) % ticks.size()]; ++k) {
            rig.midi(0xF8);
        }
        rig.frame();
    }
    const float shown = rig.value("beat.bpm");
    CHECK(shown == Approx(150.0f).margin(4.0));
    int changes = 0;
    float last = shown;
    for (int i = 0; i < 480; ++i) {
        for (int k = 0; k < ticks[static_cast<std::size_t>(i) % ticks.size()]; ++k) {
            rig.midi(0xF8);
        }
        rig.frame();
        changes += rig.value("beat.bpm") != last ? 1 : 0;
        last = rig.value("beat.bpm");
    }
    CHECK(changes == 0);
}
