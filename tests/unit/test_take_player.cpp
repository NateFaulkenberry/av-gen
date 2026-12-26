// Playing a take (ADR-3337..ADR-3339): the replay tests of ADR-3338, on takes written here from synthetic audio and
// made-up messages. No capture device, no MIDI input, no rig.

#include "app/engine.hpp"
#include "app/take_player.hpp"
#include "control/control_map.hpp"
#include "control/midi_learn.hpp"
#include "params/serialization.hpp"
#include "take/replay_input.hpp"
#include "take/take_writer.hpp"

#include "support/synth.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace avgen;
using Catch::Approx;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kRate = 48000;
constexpr double kSeconds = 3.0;

// What the test's project maps: CC 1 a knob, note 60 a gate, note 61 a toggle, note 62 an event, a route that
// integrates the knob's signal.
struct Project {
    fs::path path;
    std::string knob;    // parameter written by CC 1
    std::string gate;    // parameter held by note 60
    std::string toggle;  // parameter flipped by note 61
    std::string routed;  // parameter the integrating route moves
    std::string toggleId; // the toggle mapping's id
};

std::vector<std::string> floatParameters(app::Engine& engine) {
    std::vector<std::string> out;
    for (const params::IParameter* p : engine.params().ordered()) {
        if (p->componentCount() != 1 || !p->flags().serialized || p->path().starts_with("audio/") ||
            p->path().starts_with("sonic/") || p->path().starts_with("post/")) {
            continue;
        }
        // One that can hold what the mappings write, as written.
        params::IParameter* writable = engine.params().find(p->path());
        const float was = writable->baseComponent(0);
        writable->setBaseComponent(0, 0.1f);
        const bool low = writable->baseComponent(0) == 0.1f;
        writable->setBaseComponent(0, 0.9f);
        const bool high = writable->baseComponent(0) == 0.9f;
        writable->setBaseComponent(0, was);
        if (low && high) {
            out.push_back(p->path());
        }
    }
    return out;
}

Project makeProject(const fs::path& dir) {
    app::Engine engine(app::EngineMode::Offline);
    const std::vector<std::string> floats = floatParameters(engine);
    REQUIRE(floats.size() >= 4);
    Project project{dir / "project.json", floats[0], floats[1], floats[2], floats[3]};
    const auto map = [&](control::MidiKind kind, std::uint8_t number, const std::string& parameter,
                         const std::string& signal, bool toggle) {
        control::MidiBinding b;
        b.scope = control::MidiScope::Project;
        b.kind = kind == control::MidiKind::NoteOn ? control::MidiBindKind::Note : control::MidiBindKind::ControlChange;
        b.number = number;
        b.toggle = toggle;
        b.velocity = false; // a key writes the whole range
        b.id = "take-test-" + std::to_string(number);
        b.target.parameter = parameter;
        b.target.signal = signal;
        b.target.min = 0.1f;
        b.target.max = 0.9f;
        engine.control().map().midi.push_back(b);
    };
    map(control::MidiKind::ControlChange, 1, project.knob, "knob", false);
    map(control::MidiKind::NoteOn, 60, project.gate, "", false);
    map(control::MidiKind::NoteOn, 61, project.toggle, "", true);
    engine.control().mappingsChanged();
    for (const control::MidiBinding& b : engine.control().map().midi) {
        if (b.toggle) {
            project.toggleId = b.id;
        }
    }
    REQUIRE_FALSE(project.toggleId.empty());
    params::ModRoute route;
    route.source = "control.knob";
    route.target = project.routed;
    route.chain.integrate = true;
    engine.modulator().addRoute(route);
    engine.update(FrameTime{}); // the control channel exists
    engine.rebind();
    REQUIRE(engine.saveProject(project.path).has_value());
    return project;
}

take::TakeEvent midi(double seconds, std::uint8_t status, std::uint8_t d1, std::uint8_t d2) {
    take::TakeEvent e;
    e.kind = take::TakeEventKind::Midi;
    e.hostNs = take::kReplayOriginNs + static_cast<std::uint64_t>(seconds * 1e9);
    e.midi.kind = (status & 0xF0) == 0x90   ? control::MidiKind::NoteOn
                  : (status & 0xF0) == 0x80 ? control::MidiKind::NoteOff
                  : (status & 0xF0) == 0xB0 ? control::MidiKind::ControlChange
                                            : control::MidiKind::ProgramChange;
    e.midi.channel = status & 0x0F;
    e.midi.data1 = d1;
    e.midi.data2 = d2;
    e.midi.device = 0;
    return e;
}

fs::path makeTake(const fs::path& dir, const std::string& name, const std::vector<take::TakeEvent>& events,
                  nlohmann::json setup = nlohmann::json::object()) {
    setup["devices"] = nlohmann::json::array({{{"id", "test:keys"}, {"name", "Test keys"}}});
    if (!setup.contains("sources")) {
        setup["sources"] = nlohmann::json::array({{{"key", "one"}, {"channel", 0}}});
    }
    take::TakeWriterOptions o;
    o.takesDir = dir / "takes";
    o.name = name;
    o.startHostNs = take::kReplayOriginNs;
    o.sampleRate = kRate;
    o.channels = 2;
    o.setup = std::move(setup);
    o.startThread = false;
    o.bufferSeconds = 8.0;
    auto writer = take::TakeWriter::create(o);
    REQUIRE(writer.has_value());
    const auto n = static_cast<std::size_t>(kRate * kSeconds);
    std::vector<float> mono = testsupport::sine(220.0f, kRate, n, 0.3f);
    const std::vector<float> noise = testsupport::whiteNoise(n, 0.6f);
    for (std::size_t i = 0; i < n; ++i) {
        if (i % 24000 < 600) {
            mono[i] += noise[i];
        }
    }
    std::vector<float> stereo;
    for (const float v : mono) {
        stereo.insert(stereo.end(), {v, v});
    }
    (*writer)->audioInterleaved(stereo.data(), 2, static_cast<std::uint32_t>(n));
    for (const take::TakeEvent& e : events) {
        REQUIRE((*writer)->event(e));
    }
    (*writer)->service();
    REQUIRE((*writer)->stop(take::kReplayOriginNs + static_cast<std::uint64_t>(kSeconds * 1e9)).has_value());
    return dir / "takes" / name;
}

// The usual playing: a knob turned, a key held, a toggle, a tap inside one frame.
std::vector<take::TakeEvent> playing() {
    return {midi(0.20, 0xB0, 1, 127), midi(0.40, 0x90, 60, 100), midi(0.50, 0x90, 61, 100),
            midi(0.52, 0x80, 61, 0),   midi(1.00, 0x90, 62, 100), midi(1.005, 0x80, 62, 0),
            midi(1.50, 0xB0, 1, 30),   midi(2.00, 0x80, 60, 0)};
}

std::vector<float> state(app::Engine& engine) {
    std::vector<float> out;
    const signals::SignalBus& bus = engine.signals();
    for (std::size_t i = 0; i < bus.size(); ++i) {
        const auto id = static_cast<signals::SignalId>(i);
        out.push_back(bus.value(id));
        out.push_back(bus.event(id) ? 1.0f : 0.0f);
    }
    for (const params::IParameter* p : engine.params().ordered()) {
        for (std::size_t c = 0; c < p->componentCount(); ++c) {
            out.push_back(p->baseComponent(c));
            out.push_back(p->finalComponent(c));
        }
    }
    return out;
}

// The first signal or parameter in which two states differ, in words.
std::string difference(app::Engine& engine, const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size()) {
        return "sizes " + std::to_string(a.size()) + " and " + std::to_string(b.size());
    }
    std::size_t at = 0;
    const signals::SignalBus& bus = engine.signals();
    for (std::size_t i = 0; i < bus.size(); ++i, at += 2) {
        if (a[at] != b[at] || a[at + 1] != b[at + 1]) {
            return "signal " + bus.info(static_cast<signals::SignalId>(i)).name;
        }
    }
    for (const params::IParameter* p : engine.params().ordered()) {
        for (std::size_t c = 0; c < p->componentCount(); ++c, at += 2) {
            if (a[at] != b[at] || a[at + 1] != b[at + 1]) {
                return "parameter " + p->path();
            }
        }
    }
    return {};
}

fs::path freshDir() {
    static int serial = 0;
    const fs::path dir = testsupport::processTempDir() / ("take_player" + std::to_string(++serial));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

struct Rig {
    fs::path dir = freshDir();
    Project project = makeProject(dir);
    app::Engine engine{app::EngineMode::Offline};
    std::unique_ptr<app::TakePlayer> player;

    Rig() { REQUIRE(engine.loadProject(project.path).has_value()); }
    void open(const fs::path& take, std::uint32_t fps = 30) {
        app::TakePlayerOptions o;
        o.rate = {fps, 1};
        auto made = app::TakePlayer::open(engine, take, o);
        INFO((made ? std::string() : made.error().message));
        REQUIRE(made.has_value());
        player = std::move(*made);
    }
    void seek(std::uint64_t frame) { REQUIRE(player->seek(frame).has_value()); }
    float base(const std::string& path) { return engine.params().find(path)->baseComponent(0); }
    // Every frame's state, the second run with one frame made late.
    std::vector<std::vector<float>> run(std::uint64_t frames, std::uint64_t slowAt = ~0ull) {
        std::vector<std::vector<float>> out;
        for (std::uint64_t f = 0; f < frames; ++f) {
            if (f >= slowAt && f < slowAt + 3) {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
            }
            seek(f);
            out.push_back(state(engine));
        }
        return out;
    }
    void same(const std::vector<std::vector<float>>& a, const std::vector<std::vector<float>>& b) {
        REQUIRE(a.size() == b.size());
        for (std::size_t f = 0; f < a.size(); ++f) {
            INFO("video frame " << f << ": " << difference(engine, a[f], b[f]));
            REQUIRE(a[f] == b[f]);
        }
    }
};

} // namespace

TEST_CASE("Two replays of a take give the same values on every frame, one of them late", "[take][player]") {
    Rig rig;
    const fs::path take = makeTake(rig.dir, "same", playing());
    // At 240 fps most frames bring no new analysis hop, which is where a late frame would show.
    rig.open(take, 240);
    const auto quiet = rig.run(300);
    rig.player->stop();
    const auto late = rig.run(300, 241);
    rig.same(quiet, late);
}

TEST_CASE("A source stays active across a slow frame, by the take's clock", "[take][player]") {
    Rig rig;
    const fs::path take = makeTake(rig.dir, "stale", playing());
    // At 240 fps most frames bring no new hop, so the source is held by the 250 ms rule.
    rig.open(take, 240);
    const auto active = [&] {
        const auto id = rig.engine.signals().find("stem.one.rms");
        REQUIRE(id.has_value());
        return rig.engine.signals().value(*id) > 0.0f;
    };
    rig.seek(0);
    CHECK_FALSE(active()); // no hop yet
    for (std::uint64_t f = 240; f < 252; ++f) {
        rig.seek(f);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        rig.seek(f + 1);
        INFO("frame " << f + 1);
        CHECK(active());
    }
}

TEST_CASE("A key pressed and released inside one frame shows on exactly one frame", "[take][player]") {
    Rig rig;
    const fs::path take =
        makeTake(rig.dir, "tap", {midi(1.001, 0x90, 60, 100), midi(1.004, 0x80, 60, 0)}, {{"liveSonic", true}});
    // A pulse is gone by the end of its frame, so a route that integrates it counts the frames that had one.
    params::ModRoute count;
    count.source = "notes.noteOn";
    count.target = rig.project.toggle;
    count.chain.integrate = true;
    rig.engine.modulator().addRoute(count);
    rig.engine.rebind();
    rig.open(take);
    float counted = 0.0f;
    int up = 0;
    int fired = 0;
    const float rest = rig.base(rig.project.gate);
    for (std::uint64_t f = 0; f < 45; ++f) {
        rig.seek(f);
        up += rig.base(rig.project.gate) == Approx(0.9f) ? 1 : 0;
        const float now = rig.engine.params().find(rig.project.toggle)->finalComponent(0);
        fired += f > 0 && now != counted ? 1 : 0;
        counted = now;
    }
    CHECK(rest != Approx(0.9f));
    CHECK(up == 1);
    CHECK(fired == 1);
}

TEST_CASE("A save during playback writes the author's values and Stop puts them back", "[take][player]") {
    Rig rig;
    const float gate = rig.base(rig.project.gate);
    const float knob = rig.base(rig.project.knob);
    const fs::path take = makeTake(rig.dir, "save", playing());
    rig.open(take);
    rig.seek(20); // the key is down, the knob turned
    CHECK(rig.base(rig.project.gate) == Approx(0.9f));
    CHECK(rig.base(rig.project.knob) == Approx(0.9f));
    const fs::path saved = rig.dir / "saved.json";
    REQUIRE(rig.engine.writeProjectCopy(saved).has_value());
    app::Engine reread(app::EngineMode::Offline);
    REQUIRE(reread.loadProject(saved).has_value());
    CHECK(reread.params().find(rig.project.gate)->baseComponent(0) == Approx(gate));
    CHECK(reread.params().find(rig.project.knob)->baseComponent(0) == Approx(knob));
    rig.player->stop();
    CHECK(rig.base(rig.project.gate) == Approx(gate));
    CHECK(rig.base(rig.project.knob) == Approx(knob));
}

TEST_CASE("The header's sustain pedal and toggle state are there from the first frame", "[take][player]") {
    Rig rig;
    nlohmann::json setup = {{"liveSonic", true},
                            {"pedals", nlohmann::json::array({{{"device", 0}, {"channel", 0}}})},
                            {"values", {{rig.project.toggle, nlohmann::json::array({0.9})}}},
                            {"toggles", nlohmann::json::array({rig.project.toggleId})}};
    const fs::path take = makeTake(rig.dir, "pedal",
                                   {midi(0.30, 0x90, 64, 100), midi(0.40, 0x80, 64, 0), midi(1.0, 0x90, 61, 100),
                                    midi(1.02, 0x80, 61, 0)},
                                   setup);
    rig.open(take);
    rig.seek(0);
    CHECK(rig.base(rig.project.toggle) == Approx(0.9f));
    rig.seek(20); // released under the pedal: still sounding
    const auto held = rig.engine.signals().find("notes.held");
    REQUIRE(held.has_value());
    CHECK(rig.engine.signals().value(*held) > 0.0f);
    rig.seek(45); // the key flips the toggle from where the header had it
    CHECK(rig.base(rig.project.toggle) == Approx(0.1f));
}

TEST_CASE("A seek to a frame is the take played up to it", "[take][player]") {
    Rig rig;
    nlohmann::json setup = {{"liveSonic", true},
                            {"pedals", nlohmann::json::array({{{"device", 0}, {"channel", 0}}})}};
    const fs::path take = makeTake(rig.dir, "seek", playing(), setup);
    rig.open(take);
    const auto played = rig.run(75);
    for (const std::uint64_t f : {std::uint64_t{45}, std::uint64_t{10}, std::uint64_t{70}}) {
        rig.seek(f); // backwards from the end, then backwards, then forwards
        INFO("seek to " << f << ": " << difference(rig.engine, played[f], state(rig.engine)));
        CHECK(played[f] == state(rig.engine));
    }
}

TEST_CASE("A recorded button and live messages during playback change nothing", "[take][player]") {
    Rig rig;
    const fs::path plain = makeTake(rig.dir, "plain", playing());
    std::vector<take::TakeEvent> extra = playing();
    extra.push_back(midi(0.60, 0xC0, 3, 0)); // a program change
    take::TakeEvent play;
    play.kind = take::TakeEventKind::Osc;
    play.hostNs = take::kReplayOriginNs + 600'000'000ull;
    play.setText("/avgen/transport/play");
    extra.push_back(play);
    const fs::path noisy = makeTake(rig.dir, "buttons", extra);
    rig.open(plain);
    const auto quiet = rig.run(45);
    rig.player.reset();
    rig.open(noisy);
    std::vector<std::vector<float>> heard;
    for (std::uint64_t f = 0; f < 45; ++f) {
        if (f == 20) {
            rig.engine.control().injectMidi(std::array<std::uint8_t, 3>{0xB0, 1, 5});
            control::OscMessage m;
            m.address = "/avgen/param/" + rig.project.gate;
            m.args = {0.33f};
            rig.engine.control().injectOsc(std::move(m));
        }
        rig.seek(f);
        heard.push_back(state(rig.engine));
    }
    rig.same(quiet, heard);
    CHECK_FALSE(rig.engine.transport().snapshot().playing());
}

TEST_CASE("Each event lands on the first frame at or after its time, at 30 and at 60", "[take][player]") {
    for (const std::uint32_t fps : {30u, 60u}) {
        Rig rig;
        const fs::path take = makeTake(rig.dir, "land", {midi(0.51, 0xB0, 1, 127)});
        rig.open(take, fps);
        const auto first = static_cast<std::uint64_t>(std::ceil(0.51 * fps));
        const float rest = rig.base(rig.project.knob);
        rig.seek(first - 1);
        INFO("fps " << fps);
        CHECK(rig.base(rig.project.knob) == Approx(rest));
        rig.seek(first);
        CHECK(rig.base(rig.project.knob) == Approx(0.9f));
    }
}

TEST_CASE("Playing a take opens no capture device and no MIDI input", "[take][player]") {
    Rig rig;
    const fs::path take = makeTake(rig.dir, "devices", playing());
    rig.open(take);
    rig.seek(10);
    REQUIRE(rig.engine.audioInput() != nullptr);
    CHECK(rig.engine.audioInput()->deviceId() == "take:replay");
    CHECK_FALSE(rig.engine.control().status().midiOpen);
    CHECK_FALSE(rig.engine.control().status().oscOpen);
    rig.player->stop();
    CHECK(rig.engine.audioInput() == nullptr);
}

TEST_CASE("A take plays the same in the live engine as in an offline one", "[take][player]") {
    Rig rig;
    nlohmann::json setup = {{"liveSonic", true},
                            {"pedals", nlohmann::json::array({{{"device", 0}, {"channel", 0}}})}};
    const fs::path take = makeTake(rig.dir, "engines", playing(), setup);
    rig.open(take);
    const auto offline = rig.run(75);

    app::Engine live(app::EngineMode::Live); // Studio's; it opens nothing here
    REQUIRE(live.loadProject(rig.project.path).has_value());
    app::TakePlayerOptions o;
    o.rate = {30, 1};
    auto player = app::TakePlayer::open(live, take, o);
    REQUIRE(player.has_value());
    std::vector<std::vector<float>> played;
    for (std::uint64_t f = 0; f < 75; ++f) {
        REQUIRE((*player)->seek(f).has_value());
        played.push_back(state(live));
    }
    rig.same(offline, played);
    CHECK_FALSE(live.control().status().midiOpen);
}
