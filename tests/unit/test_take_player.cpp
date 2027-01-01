// Playing a take (ADR-3337..ADR-3339): the replay tests of ADR-3338, on takes written here from synthetic audio and
// made-up messages. No capture device, no MIDI input, no rig.

#include "export_copy.hpp"

#include "app/engine.hpp"
#include "app/take_control.hpp"
#include "app/take_playback.hpp"
#include "app/autosaver.hpp"
#include "app/take_player.hpp"
#include "app/take_recorder.hpp"
#include "app/take_render.hpp"
#include "control/control_map.hpp"
#include "control/midi_learn.hpp"
#include "params/serialization.hpp"
#include "take/replay_input.hpp"
#include "take/take_reader.hpp"
#include "take/take_writer.hpp"
#include "ui/studio/performer_controls.hpp"
#include "ui/workspace/takes_logic.hpp"

#include "support/synth.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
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

TEST_CASE("A take draws the sound it recorded, the same after a seek", "[take][player][waveform][adr3395]") {
    Rig rig;
    const fs::path take = makeTake(rig.dir, "drawn", playing());
    rig.open(take);
    rig.seek(0);
    CHECK(rig.engine.waveform().silent);
    rig.seek(45);
    const audio::WaveformWindow played = rig.engine.waveform();
    REQUIRE_FALSE(played.silent);
    CHECK(*std::ranges::max_element(played.left) > 0.25f);
    CHECK(played.left == played.right); // one signal in both
    CHECK(played.stereo == 0.0f);
    rig.seek(16); // over a burst of noise; the note alone stands still
    CHECK(rig.engine.waveform().left != played.left);
    std::this_thread::sleep_for(std::chrono::milliseconds(300)); // the machine's time is not the take's
    rig.seek(45);
    CHECK(rig.engine.waveform().left == played.left);
}

TEST_CASE("Edits made during playback are still there after a seek back, and are saved", "[take][player]") {
    Rig rig;
    const std::vector<std::string> floats = floatParameters(rig.engine);
    REQUIRE(floats.size() >= 6);
    const std::string aside = floats[4]; // nothing in the take or the project writes it
    const fs::path take = makeTake(rig.dir, "edits", playing());
    const float gate = rig.base(rig.project.gate);
    rig.open(take);
    rig.seek(90); // every key up, the knob where the take left it
    // What a person does while it plays: a value nothing plays, one the take writes, and a new route.
    rig.engine.setAuthoredBaseWithoutUndo(*rig.engine.params().find(aside), 0, 0.33f);
    rig.engine.setAuthoredBaseWithoutUndo(*rig.engine.params().find(rig.project.knob), 0, 0.25f);
    params::ModRoute route;
    route.source = "control.knob";
    route.target = floats[5];
    rig.engine.modulator().addRoute(route);
    rig.engine.rebind();
    rig.engine.bumpProjectRevision();
    const std::size_t routes = rig.engine.modulator().routes().size();

    rig.seek(5); // before the knob is turned
    CHECK(rig.base(aside) == Approx(0.33f));
    CHECK(rig.base(rig.project.knob) == Approx(0.25f));
    CHECK(rig.base(rig.project.gate) == Approx(gate));
    CHECK(rig.engine.modulator().routes().size() == routes);
    CHECK(rig.engine.projectPath() == rig.project.path);
    CHECK(rig.engine.revisions().dirty());

    rig.seek(20); // the take writes over the knob again
    REQUIRE(rig.engine.saveProject(rig.project.path).has_value());
    app::Engine reread(app::EngineMode::Offline);
    REQUIRE(reread.loadProject(rig.project.path).has_value());
    CHECK(reread.params().find(aside)->baseComponent(0) == Approx(0.33f));
    CHECK(reread.params().find(rig.project.knob)->baseComponent(0) == Approx(0.25f));
    CHECK(reread.params().find(rig.project.gate)->baseComponent(0) == Approx(gate));
    CHECK(reread.modulator().routes().size() == routes);
    rig.player->stop();
    CHECK(rig.base(rig.project.knob) == Approx(0.25f));
}

TEST_CASE("A take's own mappings stay out of the project, and a mapping made meanwhile is kept", "[take][player]") {
    Rig rig;
    control::ControlMap theirs = rig.engine.control().map();
    theirs.midi.resize(1);
    theirs.midi[0].number = 2; // the take's knob is on another controller
    const fs::path take = makeTake(rig.dir, "theirs", {midi(0.20, 0xB0, 2, 127)}, {{"control", theirs.toJson()}});
    app::TakePlayerOptions o;
    o.rate = {30, 1};
    o.useTakeMappings = true;
    auto made = app::TakePlayer::open(rig.engine, take, o);
    REQUIRE(made.has_value());
    rig.player = std::move(*made);
    rig.seek(20);
    CHECK(rig.base(rig.project.knob) == Approx(0.9f)); // the take's mapping plays
    const std::size_t mine = rig.engine.control().map().midi.size();
    control::MidiBinding added = rig.engine.control().map().midi.front();
    added.id = "take-test-added";
    added.number = 9;
    rig.engine.control().map().midi.push_back(added);
    rig.engine.control().mappingsChanged();
    rig.engine.bumpProjectRevision();
    rig.seek(5);
    rig.seek(20);
    REQUIRE(rig.engine.saveProject(rig.project.path).has_value());
    app::Engine reread(app::EngineMode::Offline);
    REQUIRE(reread.loadProject(rig.project.path).has_value());
    const auto& saved = reread.control().map().midi;
    REQUIRE(saved.size() == mine + 1);
    CHECK(saved.front().number == 1);
    CHECK(saved.back().number == 9);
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

// ---- recording (ADR-3335, ADR-3336): synthetic input only, on a clock the test turns ----

namespace {

struct Stage {
    app::Engine engine{app::EngineMode::Live}; // Studio's; it opens nothing here
    take::TakeCapture* capture = nullptr;
    std::uint64_t now = take::kReplayOriginNs;
    FixedStepClock clock{30.0};
    std::uint64_t frame = 0;
    std::vector<float> block = std::vector<float>(2 * take::TakeCapture::kBlockFrames, 0.1f);
    std::uint64_t delivered = 0;

    explicit Stage(const fs::path& project) {
        REQUIRE(engine.loadProject(project).has_value());
        auto backend = std::make_unique<take::TakeCapture>(kRate, 2);
        capture = backend.get();
        REQUIRE(engine.useAudioInputBackend(std::move(backend)).has_value());
    }
    void key(std::uint8_t status, std::uint8_t d1, std::uint8_t d2) {
        engine.control().injectMidi(std::array<std::uint8_t, 3>{status, d1, d2});
    }
    void sound(std::uint64_t frames) {
        while (frames > 0) {
            const auto n = static_cast<std::uint32_t>(std::min<std::uint64_t>(frames, take::TakeCapture::kBlockFrames));
            capture->deliver(block.data(), n);
            frames -= n;
            delivered += n;
        }
    }
    // One 30th of a second: its audio, then its video frame.
    void step() {
        ++frame;
        now = take::kReplayOriginNs + static_cast<std::uint64_t>(take::frameNanos(frame, {30, 1}));
        sound(kRate / 30);
        engine.update(clock.tick());
    }
    app::TakeRecorderOptions options(const fs::path& dir, const std::string& name) {
        app::TakeRecorderOptions o;
        o.takesDir = dir / "takes";
        o.name = name;
        o.now = [this] { return now; };
        return o;
    }
    float base(const std::string& path) { return engine.params().find(path)->baseComponent(0); }
};

} // namespace

TEST_CASE("A recorded performance plays back as it went", "[take][recorder]") {
    Rig rig;
    Stage stage(rig.project.path);
    // Before Record: a knob turned, a toggle switched on, the pedal put down.
    stage.key(0xB0, 1, 100);
    stage.key(0x90, 61, 100);
    stage.key(0x80, 61, 0);
    stage.key(0xB0, 64, 127);
    stage.engine.update(stage.clock.tick());
    stage.engine.update(stage.clock.tick());
    const float knobAtStart = stage.base(rig.project.knob);
    REQUIRE(stage.base(rig.project.toggle) == Approx(0.9f));

    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "night"));
    INFO((recorder ? std::string() : recorder.error().message));
    REQUIRE(recorder.has_value());
    CHECK((*recorder)->hasAudio());
    const auto moved = [&] {
        return std::array<float, 3>{stage.base(rig.project.knob), stage.base(rig.project.gate),
                                    stage.base(rig.project.toggle)};
    };
    std::vector<std::array<float, 3>> night;
    for (int f = 0; f < 60; ++f) {
        if (f == 6) {
            stage.key(0xB0, 1, 127);
        } else if (f == 12) {
            stage.key(0x90, 60, 100);
        } else if (f == 24) {
            stage.key(0x90, 61, 100);
            stage.key(0x80, 61, 0);
        } else if (f == 36) {
            stage.key(0xB0, 1, 30);
        } else if (f == 48) {
            stage.key(0x80, 60, 0);
        }
        stage.step();
        night.push_back(moved());
    }
    REQUIRE((*recorder)->stop().has_value());
    const std::uint64_t recorded = stage.delivered;
    stage.step(); // the input plays on; the take does not

    auto taken = take::loadTake((*recorder)->directory());
    REQUIRE(taken.has_value());
    CHECK(taken->header.frames == recorded);
    CHECK(taken->header.sampleRate == kRate);
    CHECK(taken->header.droppedEvents == 0);
    CHECK(taken->header.setup.at("values").at(rig.project.knob).at(0).get<float>() == Approx(knobAtStart));
    CHECK(taken->header.setup.at("toggles").size() == 1);
    CHECK(taken->header.setup.at("pedals").size() == 1);
    CHECK(taken->header.setup.at("startAt") == 3.0);
    CHECK(taken->header.setup.at("devices").size() == 1);

    rig.open((*recorder)->directory());
    for (std::size_t f = 0; f < night.size(); ++f) {
        // What was heard at the end of the night's frame f+1 is on the take's frame of that time.
        rig.seek(f + 1);
        const std::array<float, 3> replay{rig.base(rig.project.knob), rig.base(rig.project.gate),
                                          rig.base(rig.project.toggle)};
        INFO("frame " << f);
        CHECK(replay == night[f]);
    }
}

TEST_CASE("A key held at Record is not recorded as where the knob stood", "[take][recorder]") {
    Rig rig;
    Stage stage(rig.project.path);
    const float rest = stage.base(rig.project.gate);
    stage.key(0x90, 60, 100);
    stage.step();
    REQUIRE(stage.base(rig.project.gate) == Approx(0.9f));
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "held"));
    REQUIRE(recorder.has_value());
    stage.step();
    REQUIRE((*recorder)->stop().has_value());
    auto taken = take::loadTake((*recorder)->directory());
    REQUIRE(taken.has_value());
    CHECK(taken->header.setup.at("values").at(rig.project.gate).at(0).get<float>() == Approx(rest));
}

TEST_CASE("Input that stops arriving is silence of that length in the take", "[take][recorder]") {
    Rig rig;
    Stage stage(rig.project.path);
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "lost"));
    REQUIRE(recorder.has_value());
    for (int f = 0; f < 15; ++f) {
        stage.step();
    }
    stage.now += 2'000'000'000ull; // nothing arrives for two seconds
    stage.sound(256);
    stage.now += 1'000'000'000ull; // nor for the last one
    REQUIRE((*recorder)->stop().has_value());
    auto taken = take::loadTake((*recorder)->directory());
    REQUIRE(taken.has_value());
    CHECK(taken->header.seconds() == Approx(3.5).margin(0.02));
}

TEST_CASE("Recording is refused while a take plays, twice at once, and over a take", "[take][recorder]") {
    Rig rig;
    Stage stage(rig.project.path);
    auto first = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "one"));
    REQUIRE(first.has_value());
    CHECK_FALSE(app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "two")).has_value());
    stage.step();
    REQUIRE((*first)->stop().has_value());
    CHECK_FALSE(app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "one")).has_value());

    const fs::path take = makeTake(rig.dir, "playing", playing());
    rig.open(take);
    rig.seek(1);
    CHECK_FALSE(app::TakeRecorder::start(rig.engine, stage.options(rig.dir, "three")).has_value());
}

TEST_CASE("A take replays the live tempo it was played with, its changes included", "[take][live-tempo][adr3359]") {
    Rig rig; // the project has no tempo of its own
    take::TakeEvent change;
    change.kind = take::TakeEventKind::Tempo;
    change.hostNs = take::kReplayOriginNs + 1'000'000'000ull;
    change.position = 150.0;
    rig.open(makeTake(rig.dir, "tempo", {change}, {{"tempo", 90.0}, {"liveSonic", true}}));
    const auto bpm = [&] { return rig.engine.signals().value(*rig.engine.signals().find("beat.bpm")); };
    REQUIRE(rig.player->seek(0).has_value());
    REQUIRE(rig.player->seek(15).has_value());
    CHECK(bpm() == 90.0f);
    REQUIRE(rig.player->seek(45).has_value());
    CHECK(bpm() == 150.0f);
}

TEST_CASE("A take replays the Beat 1 it was played with", "[take][live-tempo][adr3359]") {
    Rig rig;
    take::TakeEvent mark;
    mark.kind = take::TakeEventKind::BeatMark;
    mark.hostNs = take::kReplayOriginNs + 1'300'000'000ull;
    mark.position = 0;
    rig.open(makeTake(rig.dir, "beat", {mark}, {{"tempo", 120.0}, {"liveSonic", true}}));
    const auto value = [&](const char* name) {
        return rig.engine.signals().value(*rig.engine.signals().find(name));
    };
    rig.seek(0);
    rig.seek(36); // 1.2 s: inside beat 3
    CHECK(static_cast<int>(value("beat.count")) % 4 == 2);
    rig.seek(39);
    CHECK(static_cast<int>(value("beat.count")) % 4 == 0);
    CHECK(value("beat.phase") < 0.05f);
}

TEST_CASE("A key already down when recording starts is down when the take plays", "[take][recorder]") {
    Rig rig;
    Stage stage(rig.project.path);
    stage.key(0x90, 60, 100);
    stage.step();
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "down"));
    REQUIRE(recorder.has_value());
    for (int f = 0; f < 6; ++f) {
        stage.step();
    }
    stage.key(0x80, 60, 0);
    stage.step();
    stage.step();
    const float released = stage.base(rig.project.gate); // what letting go wrote that night
    REQUIRE((*recorder)->stop().has_value());

    rig.open((*recorder)->directory());
    rig.seek(2);
    CHECK(rig.base(rig.project.gate) == Approx(0.9f));
    rig.seek(9);
    CHECK(rig.base(rig.project.gate) == Approx(released));
}

TEST_CASE("What is held before a recording that starts with the scene is in the take from its first moment",
          "[take][recorder][opening]") {
    // ADR-3459: played under the projection's logo, well before the recording begins.
    Rig rig;
    Stage stage(rig.project.path);
    stage.key(0xB0, 21, 100); // the knob
    stage.step();
    stage.key(0xB0, 64, 127); // the sustain pedal
    stage.step();
    stage.key(0x90, 60, 100);
    for (int f = 0; f < 90; ++f) { // three seconds of waiting
        stage.step();
    }
    const float knob = stage.base(rig.project.knob);
    REQUIRE(stage.base(rig.project.gate) == Approx(0.9f));
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "opening"));
    REQUIRE(recorder.has_value());
    std::vector<std::array<float, 2>> night;
    for (int f = 0; f < 30; ++f) {
        if (f == 10) {
            stage.key(0x80, 60, 0); // still sounding: the pedal
        } else if (f == 20) {
            stage.key(0xB0, 64, 0);
        }
        stage.step();
        night.push_back({stage.base(rig.project.knob), stage.base(rig.project.gate)});
    }
    REQUIRE((*recorder)->stop().has_value());
    REQUIRE(night[0][1] == Approx(0.9f));
    REQUIRE(night[15][1] == Approx(0.9f));
    REQUIRE(night[25][1] < 0.5f);

    rig.open((*recorder)->directory());
    for (std::size_t f = 0; f < night.size(); ++f) {
        rig.seek(f + 1);
        INFO("frame " << f);
        CHECK(rig.base(rig.project.knob) == Approx(knob));
        CHECK(rig.base(rig.project.gate) == night[f][1]);
    }
}

TEST_CASE("A slider moved in Perform is in the take at its time", "[take][recorder]") {
    Rig rig;
    Stage stage(rig.project.path);
    ui::studio::EnginePerformerPort port(stage.engine);
    port.quiet = true; // as during a show
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "rides"));
    REQUIRE(recorder.has_value());
    const float gainAtStart = stage.base("audio/inputGain");
    const float smoothingAtStart = stage.engine.liveSonicSmoothing();
    for (int f = 0; f < 6; ++f) {
        stage.step();
    }
    REQUIRE(port.write(ui::studio::PerformerControl::Gain, 6.0));
    REQUIRE(port.write(ui::studio::PerformerControl::Smoothing, 2.0));
    const float gainAfter = stage.base("audio/inputGain");
    for (int f = 0; f < 6; ++f) {
        stage.step();
    }
    port.reset(ui::studio::PerformerControl::Gain);
    for (int f = 0; f < 6; ++f) {
        stage.step();
    }
    REQUIRE((*recorder)->stop().has_value());

    const float authored = rig.base("audio/inputGain");
    rig.open((*recorder)->directory());
    rig.seek(3);
    CHECK(rig.base("audio/inputGain") == Approx(gainAtStart));
    CHECK(rig.engine.liveSonicSmoothing() == Approx(smoothingAtStart));
    rig.seek(9);
    CHECK(rig.base("audio/inputGain") == Approx(gainAfter));
    CHECK(rig.engine.liveSonicSmoothing() == Approx(2.0f));
    rig.seek(17);
    CHECK(rig.base("audio/inputGain") == Approx(1.0f));
    rig.player->stop();
    CHECK(rig.base("audio/inputGain") == Approx(authored));
    CHECK(rig.engine.liveSonicSmoothing() == Approx(smoothingAtStart));
}

TEST_CASE("Recording names its takes, keeps them, and stops itself before the disk is full", "[take][control]") {
    Rig rig;
    Stage stage(rig.project.path);
    std::uint64_t free = 50ull * app::kTakeBytesToStart;
    app::TakeControlOptions options;
    options.freeBytes = [&](const fs::path&) { return free; };
    options.wallClock = [] { return std::time_t{1'800'000'000}; };
    options.now = [&] { return stage.now; };
    app::TakeControl control(stage.engine, options);
    REQUIRE(control.refusal().empty());
    REQUIRE(control.start().has_value());
    CHECK_FALSE(control.start().has_value());
    CHECK(control.countIn() == Approx(3.0));
    const std::string first = control.directory().filename().string();
    CHECK(first.starts_with("Take 2027-01-1"));
    CHECK(control.directory().parent_path() == rig.project.path.parent_path() / "takes");
    for (int f = 0; f < 120; ++f) {
        stage.step();
        control.service();
    }
    CHECK(control.countIn() == 0.0);
    CHECK(control.bytes() > 100'000);
    control.stop();
    CHECK(control.notice() == "Saved " + first + " (0:04)");
    CHECK(take::loadTake(control.directory()).has_value());

    REQUIRE(control.start().has_value());
    CHECK(control.directory().filename().string() == first + " 2");
    free = app::kTakeBytesToRun - 1;
    for (int f = 0; f < 31; ++f) {
        stage.step();
        control.service();
    }
    CHECK_FALSE(control.recording());
    CHECK(control.notice().starts_with("Recording stopped: the disk is nearly full. Saved "));
    CHECK(take::loadTake(control.directory()).has_value());

    free = app::kTakeBytesToStart - 1;
    CHECK(control.refusal() == "The disk is nearly full");
    CHECK_FALSE(control.start().has_value());
}

TEST_CASE("Recording needs a saved project, and ends with its control", "[take][control]") {
    app::Engine unsaved(app::EngineMode::Live);
    app::TakeControl none(unsaved);
    CHECK(none.refusal() == "Save the project first");
    CHECK_FALSE(none.start().has_value());

    Rig rig;
    Stage stage(rig.project.path);
    fs::path taken;
    {
        app::TakeControlOptions options;
        options.now = [&] { return stage.now; };
        app::TakeControl control(stage.engine, options);
        REQUIRE(control.start().has_value());
        taken = control.directory();
        stage.step();
    }
    CHECK(stage.engine.takeRecorder() == nullptr);
    CHECK(take::loadTake(taken).has_value());
}

TEST_CASE("A take that switches projects plays each one, and leaves the first as it was", "[take][recorder][switch]") {
    Rig rig;
    const fs::path other = freshDir();
    const Project second = makeProject(other);
    Stage stage(rig.project.path);
    stage.engine.update(stage.clock.tick());
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "set"));
    REQUIRE(recorder.has_value());
    const auto moved = [&](const Project& p) {
        return std::array<float, 3>{stage.base(p.knob), stage.base(p.gate), stage.base(p.toggle)};
    };
    std::vector<std::array<float, 3>> night;
    const Project* open = &rig.project;
    for (int f = 0; f < 60; ++f) {
        if (f == 6) {
            stage.key(0xB0, 1, 127);
        } else if (f == 20) {
            REQUIRE(stage.engine.loadProject(second.path).has_value());
            open = &second;
        } else if (f == 26) {
            stage.key(0x90, 60, 100);
        } else if (f == 34) {
            stage.key(0x80, 60, 0);
            stage.key(0xB0, 1, 30);
        } else if (f == 44) {
            REQUIRE(stage.engine.loadProject(rig.project.path).has_value());
            open = &rig.project;
        } else if (f == 50) {
            stage.key(0xB0, 1, 80);
        }
        stage.step();
        night.push_back(moved(*open));
    }
    REQUIRE((*recorder)->stop().has_value());
    const fs::path taken = (*recorder)->directory();
    CHECK(fs::exists(taken / "scene-1.json"));
    CHECK(fs::exists(taken / "scene-2.json"));

    CHECK_FALSE(rig.engine.takeReplaying());
    rig.open(taken);
    CHECK(rig.engine.takeReplaying()); // work finishing now keeps its result
    const std::vector<float> before = {rig.base(rig.project.knob), rig.base(rig.project.gate)};
    for (std::size_t f = 0; f < night.size(); ++f) {
        rig.seek(f + 1);
        const bool away = f >= 20 && f < 44;
        const Project& p = away ? second : rig.project;
        INFO("frame " << f);
        CHECK(rig.engine.projectPath() == p.path);
        CHECK(std::array<float, 3>{rig.base(p.knob), rig.base(p.gate), rig.base(p.toggle)} == night[f]);
    }
    rig.seek(30); // back, into the middle of the other project
    CHECK(rig.engine.projectPath() == second.path);
    CHECK(rig.base(second.gate) == night[29][1]);
    rig.player->stop();
    CHECK(rig.engine.projectPath() == rig.project.path);
    CHECK(rig.base(rig.project.knob) == before[0]);
    CHECK(rig.base(rig.project.gate) == before[1]);
    rig.player.reset();
    CHECK_FALSE(rig.engine.takeReplaying());
    fs::remove(second.path);
    const auto refused = app::TakePlayer::open(rig.engine, taken);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message.starts_with("the take switches to 'project'"));
}

TEST_CASE("A take's song is read where the transport was that night", "[take][recorder][switch]") {
    Rig rig;
    Stage stage(rig.project.path);
    stage.engine.seekSeconds(10.0);
    REQUIRE(stage.engine.play().has_value());
    stage.engine.update(stage.engine.tick(stage.clock));
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "song"));
    REQUIRE(recorder.has_value());
    const auto seconds = [](app::Engine& e) {
        const auto id = e.signals().find("time.seconds");
        REQUIRE(id.has_value());
        return e.signals().value(*id);
    };
    std::vector<float> night;
    for (int f = 0; f < 45; ++f) {
        if (f == 30) {
            stage.engine.seekSeconds(40.0);
        }
        ++stage.frame;
        stage.now = take::kReplayOriginNs + static_cast<std::uint64_t>(take::frameNanos(stage.frame, {30, 1}));
        stage.sound(kRate / 30);
        stage.engine.update(stage.engine.tick(stage.clock));
        night.push_back(seconds(stage.engine));
    }
    REQUIRE((*recorder)->stop().has_value());
    REQUIRE(night[5] > 10.0f);
    rig.open((*recorder)->directory());
    for (std::size_t f = 0; f < night.size(); ++f) {
        rig.seek(f + 1);
        INFO("frame " << f);
        CHECK(std::abs(seconds(rig.engine) - night[f]) < 0.05f);
    }
}

TEST_CASE("Watching a take follows its sound, then puts the project back", "[take][playback]") {
    Rig rig;
    Stage stage(rig.project.path);
    stage.engine.update(stage.clock.tick());
    app::TakeRecorderOptions o = stage.options(rig.dir, "watched");
    o.countInSeconds = 0.5;
    auto recorder = app::TakeRecorder::start(stage.engine, o);
    REQUIRE(recorder.has_value());
    for (int f = 0; f < 60; ++f) {
        if (f == 30) {
            stage.key(0xB0, 1, 127);
        }
        stage.step();
    }
    REQUIRE((*recorder)->stop().has_value());
    const float before = rig.base(rig.project.knob);

    double now = 100.0;
    app::TakePlaybackOptions options;
    options.now = [&] { return now; };
    options.output = audio::AudioPlayer::Output::Pulled;
    auto playback = app::TakePlayback::start(rig.engine, rig.dir / "takes" / "watched", options);
    INFO((playback ? std::string() : playback.error().message));
    REQUIRE(playback.has_value());
    app::TakePlayback& p = **playback;
    REQUIRE(p.hasSound());
    CHECK(p.name() == "watched");
    CHECK(p.length() == Approx(1.5).margin(0.05));
    CHECK(p.seconds() == 0.0); // the count-in is behind it
    CHECK(rig.base(rig.project.knob) == before);
    // The wall clock running on moves nothing while the sound has not.
    now += 5.0;
    CHECK(p.service());
    CHECK(p.seconds() < 0.05);
    std::vector<float> block(2 * 480);
    const auto hear = [&](int tenMs) {
        for (int i = 0; i < tenMs; ++i) {
            p.sound()->pull(block);
        }
    };
    hear(80);
    CHECK(p.service());
    CHECK(p.seconds() == Approx(0.8).margin(0.05));
    CHECK(rig.base(rig.project.knob) != before);
    hear(200);
    CHECK_FALSE(p.service());
    CHECK_FALSE(p.playing());
    CHECK(p.problem().empty());
    CHECK(rig.base(rig.project.knob) == before);
    CHECK(rig.engine.takeRun() == nullptr);
}

TEST_CASE("A render's frames are the take's, and its sound is the take's and the song", "[take][render]") {
    Rig rig;
    Stage stage(rig.project.path);
    stage.engine.update(stage.clock.tick());
    app::TakeRecorderOptions o = stage.options(rig.dir, "filmed");
    o.countInSeconds = 0.5;
    auto recorder = app::TakeRecorder::start(stage.engine, o);
    REQUIRE(recorder.has_value());
    for (int f = 0; f < 60; ++f) {
        if (f == 30) {
            stage.key(0xB0, 1, 127);
        }
        stage.step();
    }
    REQUIRE((*recorder)->stop().has_value());
    const fs::path taken = rig.dir / "takes" / "filmed";

    auto render = app::TakeRender::open(taken, 30.0);
    REQUIRE(render.has_value());
    CHECK((*render)->length() == Approx(1.5));
    CHECK((*render)->framesBefore(0.0) == 15);
    CHECK((*render)->framesBefore(1.0) == 45);
    const float before = rig.base(rig.project.knob);
    std::vector<std::vector<float>> frames;
    for (int f = 0; f < 40; ++f) {
        const auto time = (*render)->next(rig.engine);
        REQUIRE(time.has_value());
        frames.push_back(state(rig.engine));
    }
    CHECK(rig.base(rig.project.knob) != before);
    render->reset();
    CHECK(rig.base(rig.project.knob) == before);
    rig.open(taken);
    for (std::size_t f = 0; f < frames.size(); ++f) {
        rig.seek(f);
        INFO("frame " << f);
        CHECK(state(rig.engine) == frames[f]);
    }
    rig.player.reset();

    // The stage's input is 0.1 everywhere.
    auto again = app::TakeRender::open(taken, 30.0);
    const fs::path out = rig.dir / "sound.wav";
    const auto alone = (*again)->writeSound(nullptr, 0.0, out);
    REQUIRE(alone.has_value());
    REQUIRE(*alone);
    auto written = audio::AudioFile::load(out);
    REQUIRE(written.has_value());
    CHECK(written->sampleRate() == kRate);
    CHECK(written->channels() == 2);
    CHECK(written->frameCount() == static_cast<std::uint64_t>(1.5 * kRate));
    CHECK(written->interleaved()[1000] == Approx(0.1f).margin(1e-4));

    // A sound that arrived late is moved earlier: what is past the take's end is silence.
    REQUIRE((*again)->writeSound(nullptr, 500.0, out).value());
    auto moved = audio::AudioFile::load(out);
    REQUIRE(moved.has_value());
    CHECK(moved->interleaved()[1000] == Approx(0.1f).margin(1e-4));
    CHECK(moved->interleaved()[moved->interleaved().size() - 2] == 0.0f);

    // The stage's transport was stopped, so the song is not in it.
    const audio::AudioFile song = audio::AudioFile::fromInterleaved(std::vector<float>(2 * kRate * 4, 0.25f), 2, kRate);
    REQUIRE((*again)->writeSound(&song, 0.0, out).value());
    CHECK(audio::AudioFile::load(out)->interleaved()[1000] == Approx(0.1f).margin(1e-4));
}

TEST_CASE("A take with recorded input renders with its recording alone, the song playing or not", "[take][render]") {
    Rig rig;
    Stage stage(rig.project.path);
    REQUIRE(stage.engine.play().has_value());
    stage.engine.update(stage.engine.tick(stage.clock));
    app::TakeRecorderOptions o = stage.options(rig.dir, "sung");
    o.countInSeconds = 0.0;
    auto recorder = app::TakeRecorder::start(stage.engine, o);
    REQUIRE(recorder.has_value());
    for (int f = 0; f < 30; ++f) {
        if (f == 15) {
            stage.engine.pause();
        }
        ++stage.frame;
        stage.now = take::kReplayOriginNs + static_cast<std::uint64_t>(take::frameNanos(stage.frame, {30, 1}));
        stage.sound(kRate / 30);
        stage.engine.update(stage.engine.tick(stage.clock));
    }
    REQUIRE((*recorder)->stop().has_value());
    auto render = app::TakeRender::open(rig.dir / "takes" / "sung", 30.0);
    REQUIRE(render.has_value());
    const audio::AudioFile song = audio::AudioFile::fromInterleaved(std::vector<float>(2 * kRate * 4, 0.25f), 2, kRate);
    const fs::path out = rig.dir / "mix.wav";
    const auto wrote = (*render)->writeSound(&song, 0.0, out);
    INFO((wrote ? std::string() : wrote.error().message));
    REQUIRE(wrote.has_value());
    REQUIRE(*wrote);
    const auto mixed = audio::AudioFile::load(out);
    REQUIRE(mixed.has_value());
    // ADR-3375: nobody heard the song while the input was open, so it is not in the video.
    CHECK(mixed->interleaved()[2 * (kRate / 4)] == Approx(0.1f).margin(1e-3));
    CHECK(mixed->interleaved()[2 * (kRate * 3 / 4)] == Approx(0.1f).margin(1e-3));
}

TEST_CASE("Takes are listed, finished after a crash, and renamed without overwriting", "[take][library]") {
    Rig rig;
    const fs::path takes = rig.dir / "takes";
    makeTake(rig.dir, "first", playing());
    makeTake(rig.dir, "second", playing());
    // A take cut short: its description still says it is being recorded and nothing holds it.
    const fs::path cut = makeTake(rig.dir, "cut", playing());
    auto header = nlohmann::json::parse(std::ifstream(cut / take::kHeaderFile));
    header["state"] = "recording";
    std::ofstream(cut / take::kHeaderFile) << header.dump();
    REQUIRE_FALSE(take::loadTake(cut).has_value());
    take::recoverCutTakes(takes);
    CHECK(take::loadTake(cut).has_value());

    const std::vector<take::TakeSummary> list = take::listTakes(takes);
    REQUIRE(list.size() == 3);
    CHECK(list[0].name == "cut");
    CHECK(list[0].state == "recovered");
    CHECK(list[0].sound);
    CHECK(list[0].seconds == Approx(kSeconds));

    CHECK_FALSE(take::renameTake(takes / "first", "second").has_value());
    CHECK_FALSE(take::renameTake(takes / "first", "../out").has_value());
    const auto renamed = take::renameTake(takes / "first", "opening number");
    REQUIRE(renamed.has_value());
    CHECK_FALSE(fs::exists(takes / "first"));
    const auto loaded = take::loadTake(*renamed);
    REQUIRE(loaded.has_value());
    CHECK(loaded->header.name == "opening number");

    Stage stage(rig.project.path);
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "live"));
    REQUIRE(recorder.has_value());
    CHECK(take::takeBeingRecorded(takes / "live"));
    CHECK_FALSE(take::renameTake(takes / "live", "other").has_value());
    take::recoverCutTakes(takes); // leaves the one being recorded alone
    CHECK((*recorder)->recording());
    REQUIRE((*recorder)->stop().has_value());
    CHECK_FALSE(take::takeBeingRecorded(takes / "live"));
}

TEST_CASE("The takes list has a new take the moment recording ends, and repairs nothing during a show", "[take][library][takes]") {
    Rig rig;
    const fs::path takes = rig.dir / "takes";
    makeTake(rig.dir, "first", playing());
    ui::workspace::TakesShelf shelf;
    const auto start = std::chrono::steady_clock::now();
    const auto ms = [&](int n) { return start + std::chrono::milliseconds(n); };
    CHECK(shelf.view(takes, "live", ms(0), false).rows.size() == 1);
    const fs::path live = makeTake(rig.dir, "live", playing());
    CHECK(shelf.view(takes, "live", ms(10), false).rows.size() == 1); // read once a second
    CHECK(shelf.view(takes, "", ms(20), false).rows.size() == 2);     // Stop: at once

    auto header = nlohmann::json::parse(std::ifstream(live / take::kHeaderFile));
    header["state"] = "recording";
    std::ofstream(live / take::kHeaderFile) << header.dump();
    CHECK_FALSE(shelf.view(takes, "", ms(9000), false).rows.at(1).canPlay);
    CHECK_FALSE(take::loadTake(live).has_value()); // a damaged take is not mended beside a show
    CHECK(shelf.view(takes, "", ms(9100), true).rows.at(1).canPlay); // Show setup mends it, straight after
    REQUIRE(take::renameTake(live, "encore").has_value());
    shelf.changed();
    CHECK(shelf.view(takes, "", ms(9110), true).rows.at(0).name == "encore");
}

TEST_CASE("Deleting a take hands its folder to the Trash, and never a take being recorded", "[take][library]") {
    Rig rig;
    const fs::path takes = rig.dir / "takes";
    makeTake(rig.dir, "kept", playing());
    std::vector<fs::path> binned;
    const auto bin = [&](const fs::path& p) -> Result<void> {
        binned.push_back(p);
        return {};
    };
    fs::create_directories(takes / "not a take");
    CHECK_FALSE(take::trashTake(takes / "not a take", bin).has_value());
    CHECK_FALSE(take::trashTake(takes / "missing", bin).has_value());

    Stage stage(rig.project.path);
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "live"));
    REQUIRE(recorder.has_value());
    CHECK_FALSE(take::trashTake(takes / "live", bin).has_value());
    CHECK(binned.empty());
    REQUIRE((*recorder)->stop().has_value());

    CHECK(take::trashTake(takes / "kept", bin).has_value());
    CHECK(binned == std::vector<fs::path>{takes / "kept"});
}

TEST_CASE("The Takes list says each take's length and state", "[take][library]") {
    namespace ws = avgen::ui::workspace;
    const std::vector<take::TakeSummary> found = {{"a", "complete", 252.4, true},
                                                  {"b", "recovered", 3727.0, true},
                                                  {"c", "failed", 1.0, true},
                                                  {"d", "complete", 9.0, false},
                                                  {"e", "recording", 0.0, true}};
    const ws::TakesView view = ws::takesView(found, "e");
    REQUIRE(view.rows.size() == 5);
    CHECK(view.rows[0].length == "4:12");
    CHECK(view.rows[0].status.empty());
    CHECK(view.rows[1].length == "1:02:07");
    CHECK(view.rows[1].status == "Recovered");
    CHECK(view.rows[2].status == "Unfinished");
    CHECK(view.rows[2].warn);
    CHECK(view.rows[3].status == "No sound");
    CHECK(view.rows[4].status == "Recording");
    CHECK(view.rows[4].busy);
    CHECK(view.rows[4].length.empty());
    // Only a finished or recovered take can be played or rendered.
    CHECK(view.rows[0].canPlay);
    CHECK(view.rows[1].canPlay);
    CHECK_FALSE(view.rows[2].canPlay);
    CHECK(view.rows[3].canPlay);
    CHECK_FALSE(view.rows[4].canPlay);
}

TEST_CASE("Save As carries the takes, and an export takes them only when asked", "[take][library][saveas]") {
    Rig rig;
    makeTake(rig.dir, "kept", playing());
    const fs::path other = rig.dir / "elsewhere";
    fs::create_directories(other);
    const auto saved = rig.engine.saveProjectAs(other / "copy.json", app::Engine::SaveAsOptions{});
    INFO((saved ? std::string() : saved.error().message));
    REQUIRE(saved.has_value());
    const auto copied = take::loadTake(other / "takes" / "kept");
    REQUIRE(copied.has_value());
    CHECK(copied->header.frames == static_cast<std::uint64_t>(kRate * kSeconds));
    CHECK(fs::exists(rig.dir / "takes" / "kept")); // the old project keeps its own

    const fs::path shared = rig.dir / "Shared.avgen"; // beside `elsewhere`, where the session is now
    REQUIRE(exportCopy(rig.engine, shared).has_value());
    CHECK_FALSE(fs::exists(shared / "takes"));
    REQUIRE(exportCopy(rig.engine, shared, {.recordings = true}, true).has_value());
    CHECK(take::loadTake(shared / "takes" / "kept").has_value());
}

// The join with the MIDI sync work (ADR-3335, ADR-3359): what was played with a live tempo replays with it.
namespace {

struct Beat {
    float bpm = 0.0f;
    float count = 0.0f;
    float phase = 0.0f;
};

Beat beatOf(app::Engine& engine) {
    const auto value = [&](const char* name) {
        const auto id = engine.signals().find(name);
        REQUIRE(id.has_value());
        return engine.signals().value(*id);
    };
    return {value("beat.bpm"), value("beat.count"), value("beat.phase")};
}

// The count-in is 90 frames: the performance, and what is compared, starts after it.
constexpr std::size_t kPerformance = 90;

// `marked`: frames a mark was made on. A recorded mark takes effect on the first frame at or after its time, which may be
// the next one, so those frames are not compared.
void sameBeats(Rig& rig, const std::vector<Beat>& night, std::initializer_list<std::size_t> marked = {}) {
    for (std::size_t f = kPerformance; f < night.size(); ++f) {
        if (std::find(marked.begin(), marked.end(), f) != marked.end()) {
            continue;
        }
        rig.seek(f + 1);
        const Beat replay = beatOf(rig.engine);
        INFO("frame " << f << ": night " << night[f].bpm << " bpm, beat " << night[f].count << " + " << night[f].phase
                      << "; replay " << replay.bpm << " bpm, beat " << replay.count << " + " << replay.phase);
        CHECK(replay.bpm == Approx(night[f].bpm).margin(0.5));
        // The position in beats: count and phase apart would disagree by a rounding on a beat's edge.
        CHECK(replay.count + replay.phase == Approx(night[f].count + night[f].phase).margin(0.09));
    }
}

} // namespace

TEST_CASE("A take recorded on a MIDI clock replays its tempo and beats with no clock there", "[take][recorder][adr3359]") {
    Rig rig;
    Stage stage(rig.project.path);
    const auto clockByte = [&] { stage.engine.control().injectMidi(std::array<std::uint8_t, 1>{0xF8}); };
    const auto frame = [&] {
        clockByte(); // one a frame at 30 frames a second: 75 bpm
        stage.step();
    };
    for (int f = 0; f < 60; ++f) {
        frame();
    }
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "clocked"));
    REQUIRE(recorder.has_value());
    std::vector<Beat> night;
    for (int f = 0; f < 240; ++f) {
        frame();
        night.push_back(beatOf(stage.engine));
    }
    REQUIRE((*recorder)->stop().has_value());
    REQUIRE(night.back().bpm == Approx(75.0f).margin(0.5));

    // This machine's chosen clock device is another one: the take follows its own and leaves the choice alone.
    rig.engine.control().setClockDevice("this mac's box");
    rig.open((*recorder)->directory());
    sameBeats(rig, night);
    rig.player->stop();
    CHECK(rig.engine.control().clockDevice() == "this mac's box");
}

TEST_CASE("Tap and Beat 1 now replay as they were played, and the project's tempo comes back", "[take][recorder][adr3359]") {
    Rig rig;
    Stage stage(rig.project.path);
    const auto map = [&](std::uint8_t note, control::MidiAction action) {
        control::MidiBinding b;
        b.scope = control::MidiScope::Project;
        b.kind = control::MidiBindKind::Note;
        b.number = note;
        b.id = "join-" + std::to_string(note);
        b.target.action = action;
        stage.engine.control().map().midi.push_back(b);
        stage.engine.control().mappingsChanged();
    };
    map(70, control::MidiAction::TapTempo);
    map(71, control::MidiAction::BeatOne);
    stage.step();
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "tapped"));
    REQUIRE(recorder.has_value());
    std::vector<Beat> night;
    for (int f = 0; f < 240; ++f) {
        if (f == 100 || f == 120 || f == 140 || f == 160) { // every 2/3 s, on the wall clock as taps are: 90 bpm
            if (f != 100) {
                std::this_thread::sleep_for(std::chrono::milliseconds(667));
            }
            stage.key(0x90, 70, 100);
            stage.key(0x80, 70, 0);
        } else if (f == 197) {
            stage.key(0x90, 71, 100);
            stage.key(0x80, 71, 0);
        }
        stage.step();
        night.push_back(beatOf(stage.engine));
    }
    REQUIRE((*recorder)->stop().has_value());
    // At most 90: a busy machine sleeps longer than asked, and the taps are then that much slower.
    REQUIRE(night.back().bpm > 60.0f);
    REQUIRE(night.back().bpm < 94.0f);

    rig.engine.setTempoOverride(101.0); // the person's, set after the night
    rig.open((*recorder)->directory());
    sameBeats(rig, night, {100, 120, 140, 160, 197});
    rig.player->stop();
    CHECK(rig.engine.resolvedTempo().second == Approx(101.0));
}

TEST_CASE("Notes the pedal holds when recording starts, and after, replay the same", "[take][recorder][adr3359]") {
    Rig rig;
    Stage stage(rig.project.path);
    constexpr float kReleased = 0.1f; // the mapping's low end
    stage.key(0xB0, 64, 127);
    stage.key(0x90, 60, 100);
    stage.step();
    stage.key(0x80, 60, 0); // let go under the pedal: still sounding
    stage.step();
    REQUIRE(stage.base(rig.project.gate) == Approx(0.9f));
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "pedal"));
    REQUIRE(recorder.has_value());
    std::vector<float> night;
    for (int f = 0; f < 40; ++f) {
        if (f == 10) {
            stage.key(0xB0, 64, 0);
        } else if (f == 20) {
            stage.key(0xB0, 64, 127);
            stage.key(0x90, 60, 100);
            stage.key(0x80, 60, 0);
        } else if (f == 30) {
            stage.key(0xB0, 64, 0);
        }
        stage.step();
        night.push_back(stage.base(rig.project.gate));
    }
    REQUIRE((*recorder)->stop().has_value());
    REQUIRE(night[5] == Approx(0.9f));
    REQUIRE(night[15] == Approx(kReleased));
    REQUIRE(night[25] == Approx(0.9f));

    rig.open((*recorder)->directory());
    for (std::size_t f = 0; f < night.size(); ++f) {
        rig.seek(f + 1);
        INFO("frame " << f);
        CHECK(rig.base(rig.project.gate) == night[f]);
    }
}

TEST_CASE("Recorded app actions do nothing on replay", "[take][player][adr3359]") {
    Rig rig;
    const std::array<control::MidiAction, 7> actions = control::kMidiActions;
    for (std::size_t i = 0; i < actions.size(); ++i) {
        control::MidiBinding b;
        b.scope = control::MidiScope::Project;
        b.kind = control::MidiBindKind::Note;
        b.number = static_cast<std::uint8_t>(70 + i);
        b.id = "join-" + std::to_string(70 + i);
        b.target.action = actions[i];
        rig.engine.control().map().midi.push_back(b);
    }
    rig.engine.control().mappingsChanged();
    std::vector<take::TakeEvent> events;
    for (std::size_t i = 0; i < actions.size(); ++i) {
        events.push_back(midi(0.2 + 0.1 * static_cast<double>(i), 0x90, static_cast<std::uint8_t>(70 + i), 100));
    }
    rig.open(makeTake(rig.dir, "buttons", events, {{"tempo", 90.0}, {"liveSonic", true}}));
    rig.seek(0);
    const double position = rig.engine.positionSeconds();
    for (std::uint64_t f = 1; f < 45; ++f) {
        rig.seek(f);
        CHECK(rig.engine.control().takeRecordToggles() == 0);
        CHECK(rig.engine.control().takeLiveSceneSteps() == 0);
        CHECK_FALSE(rig.engine.isPlaying());
        CHECK(beatOf(rig.engine).bpm == 90.0f);
    }
    CHECK(rig.engine.positionSeconds() == Approx(position).margin(1.5));
}

TEST_CASE("Work started before a take is still for the song after the take has been to another project",
          "[take][player]") {
    Rig rig;
    const fs::path other = freshDir();
    const Project second = makeProject(other);
    const fs::path song = rig.dir / "song.wav";
    REQUIRE(audio::AudioFile::fromInterleaved(testsupport::sine(220.0f, kRate, kRate), 1, kRate)
                .writeWav(song)
                .has_value());
    REQUIRE(rig.engine.loadAudio(song).has_value());
    REQUIRE(rig.engine.saveProject(rig.project.path).has_value());
    const fs::path otherSong = other / "song.wav";
    REQUIRE(audio::AudioFile::fromInterleaved(testsupport::sine(330.0f, kRate, kRate / 2), 1, kRate)
                .writeWav(otherSong)
                .has_value());
    {
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadProject(second.path).has_value());
        REQUIRE(engine.loadAudio(otherSong).has_value());
        REQUIRE(engine.saveProject(second.path).has_value());
    }

    Stage stage(rig.project.path);
    stage.engine.update(stage.clock.tick());
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "away"));
    REQUIRE(recorder.has_value());
    for (int f = 0; f < 30; ++f) {
        if (f == 10) {
            REQUIRE(stage.engine.loadProject(second.path).has_value());
        }
        stage.step();
    }
    REQUIRE((*recorder)->stop().has_value());

    const std::uint64_t audio = rig.engine.audioRevision(); // what a song analysis started now would remember
    rig.open((*recorder)->directory());
    rig.seek(20);
    REQUIRE(rig.engine.projectPath() == second.path);
    CHECK_FALSE(rig.engine.sameAudioAs(audio)); // the other project's
    rig.player.reset();
    REQUIRE(rig.engine.projectPath() == rig.project.path);
    CHECK(rig.engine.audioRevision() != audio); // the song was loaded again
    CHECK(rig.engine.sameAudioAs(audio));
    REQUIRE(rig.engine.loadAudio(song).has_value()); // the person's own change of audio
    CHECK_FALSE(rig.engine.sameAudioAs(audio));
}

// ADR-3375: a live input sets the project's song aside, and a take's recorded input does the same.
TEST_CASE("A take with recorded input replays with the song set aside, and gives it back", "[take][player]") {
    Rig rig;
    const fs::path song = rig.dir / "song.wav";
    REQUIRE(audio::AudioFile::fromInterleaved(testsupport::sine(220.0f, kRate, kRate), 1, kRate)
                .writeWav(song)
                .has_value());
    REQUIRE(rig.engine.loadAudio(song).has_value());
    REQUIRE(rig.engine.saveProject(rig.project.path).has_value());

    Stage stage(rig.project.path);
    CHECK(stage.engine.audioFile() == nullptr); // as it was live
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "over"));
    REQUIRE(recorder.has_value());
    for (int f = 0; f < 15; ++f) {
        stage.step();
    }
    REQUIRE((*recorder)->stop().has_value());

    const std::uint64_t audio = rig.engine.audioRevision();
    rig.open((*recorder)->directory());
    rig.seek(10);
    CHECK(rig.engine.audioFile() == nullptr);
    CHECK_FALSE(rig.engine.sameAudioAs(audio));
    rig.player.reset();
    CHECK(rig.engine.audioFile() != nullptr);
    CHECK(rig.engine.sameAudioAs(audio)); // work started before the take still applies
}

TEST_CASE("A take played to the project's song with only MIDI in replays with that song", "[take][recorder]") {
    Rig rig;
    const fs::path song = rig.dir / "song.wav";
    REQUIRE(audio::AudioFile::fromInterleaved(testsupport::sine(220.0f, kRate, kRate * 4), 1, kRate)
                .writeWav(song)
                .has_value());
    REQUIRE(rig.engine.loadAudio(song).has_value());
    REQUIRE(rig.engine.saveProject(rig.project.path).has_value());

    app::Engine night{app::EngineMode::Offline}; // no input, and no output device
    REQUIRE(night.loadProject(rig.project.path).has_value());
    REQUIRE(night.play().has_value());
    FixedStepClock clock{30.0};
    night.update(night.tick(clock));
    std::uint64_t frame = 0;
    std::uint64_t now = take::kReplayOriginNs;
    app::TakeRecorderOptions o;
    o.takesDir = rig.dir / "takes";
    o.name = "sung-midi";
    o.now = [&] { return now; };
    o.countInSeconds = 0.0;
    auto recorder = app::TakeRecorder::start(night, o);
    INFO((recorder ? std::string() : recorder.error().message));
    REQUIRE(recorder.has_value());
    CHECK_FALSE((*recorder)->hasAudio());
    const auto level = [](app::Engine& e) {
        const auto id = e.signals().find("audio.rms");
        REQUIRE(id.has_value());
        return e.signals().value(*id);
    };
    std::vector<float> heard;
    for (int f = 0; f < 45; ++f) {
        now = take::kReplayOriginNs + static_cast<std::uint64_t>(take::frameNanos(++frame, {30, 1}));
        night.update(night.tick(clock));
        heard.push_back(level(night));
    }
    REQUIRE((*recorder)->stop().has_value());
    REQUIRE(heard.back() > 0.1f);

    rig.open((*recorder)->directory());
    for (std::size_t f = 0; f < heard.size(); ++f) {
        rig.seek(f + 1);
        INFO("frame " << f);
        CHECK(level(rig.engine) == Approx(heard[f]).margin(0.02));
    }
    CHECK(rig.engine.audioFile() != nullptr); // what a render mixes into the video's sound
    CHECK(rig.engine.track() != nullptr);
}

namespace {

// A project whose own song is four seconds long, and a take played to it with no audio input: an offline engine, so
// nothing is opened on this machine. `night` is stepped `frames` times at 30 a second; `at` acts before each.
struct SongNight {
    Rig& rig;
    app::Engine engine{app::EngineMode::Offline};
    FixedStepClock clock{30.0};
    std::uint64_t frame = 0;
    std::uint64_t now = take::kReplayOriginNs;

    explicit SongNight(Rig& r) : rig(r) {
        const fs::path song = rig.dir / "song.wav";
        REQUIRE(audio::AudioFile::fromInterleaved(testsupport::sine(220.0f, kRate, kRate * 4), 1, kRate)
                    .writeWav(song)
                    .has_value());
        REQUIRE(rig.engine.loadAudio(song).has_value());
        REQUIRE(rig.engine.saveProject(rig.project.path).has_value());
        REQUIRE(engine.loadProject(rig.project.path).has_value());
    }
    fs::path record(const std::string& name, int frames, const std::function<void(int)>& at) {
        REQUIRE(engine.play().has_value());
        engine.update(engine.tick(clock));
        app::TakeRecorderOptions o;
        o.takesDir = rig.dir / "takes";
        o.name = name;
        o.now = [this] { return now; };
        o.countInSeconds = 0.0;
        auto recorder = app::TakeRecorder::start(engine, o);
        REQUIRE(recorder.has_value());
        CHECK_FALSE((*recorder)->hasAudio());
        for (int f = 0; f < frames; ++f) {
            at(f);
            now = take::kReplayOriginNs + static_cast<std::uint64_t>(take::frameNanos(++frame, {30, 1}));
            engine.update(engine.tick(clock));
        }
        REQUIRE((*recorder)->stop().has_value());
        return (*recorder)->directory();
    }
};

} // namespace

TEST_CASE("A take with no recorded input renders with the song where the transport was playing", "[take][render]") {
    Rig rig;
    SongNight night(rig);
    const fs::path taken = night.record("silent-input", 30, [&](int f) {
        if (f == 15) {
            night.engine.pause();
        }
    });
    auto render = app::TakeRender::open(taken, 30.0);
    REQUIRE(render.has_value());
    const audio::AudioFile song = audio::AudioFile::fromInterleaved(std::vector<float>(2 * kRate * 4, 0.25f), 2, kRate);
    const fs::path out = rig.dir / "mix.wav";
    const auto wrote = (*render)->writeSound(&song, 0.0, out);
    INFO((wrote ? std::string() : wrote.error().message));
    REQUIRE(wrote.has_value());
    REQUIRE(*wrote);
    const auto mixed = audio::AudioFile::load(out);
    REQUIRE(mixed.has_value());
    CHECK(mixed->interleaved()[2 * (kRate / 4)] == Approx(0.25f).margin(1e-3));
    CHECK(mixed->interleaved()[2 * (kRate * 3 / 4)] == Approx(0.0f).margin(1e-3));
}

TEST_CASE("Watching a take with no recorded input plays the song with the take's transport", "[take][playback]") {
    Rig rig;
    SongNight night(rig);
    // Plays from the start, pauses at 1 s, and goes on from 2 s at 2 s into the take.
    const fs::path taken = night.record("watched-song", 90, [&](int f) {
        if (f == 30) {
            night.engine.pause();
        } else if (f == 60) {
            night.engine.seekSeconds(2.0);
            REQUIRE(night.engine.play().has_value());
        }
    });
    rig.engine.seekSeconds(1.5); // where the person was, not playing
    double now = 100.0;
    app::TakePlaybackOptions options;
    options.now = [&] { return now; };
    options.output = audio::AudioPlayer::Output::Pulled;
    auto playback = app::TakePlayback::start(rig.engine, taken, options);
    INFO((playback ? std::string() : playback.error().message));
    REQUIRE(playback.has_value());
    app::TakePlayback& p = **playback;
    REQUIRE(p.hasSound());
    REQUIRE(p.sound() != nullptr);
    CHECK(p.sound()->isPlaying());
    CHECK(p.sound()->positionSeconds() == Approx(0.0).margin(0.15));
    const auto reach = [&](double seconds) {
        now = 100.0 + seconds;
        REQUIRE(p.service());
    };
    reach(0.5);
    CHECK(p.sound()->isPlaying());
    CHECK(p.sound()->positionSeconds() == Approx(0.5).margin(0.15));
    reach(1.5);
    CHECK_FALSE(p.sound()->isPlaying());
    reach(2.5);
    CHECK(p.sound()->isPlaying());
    CHECK(p.sound()->positionSeconds() == Approx(2.5).margin(0.15));
    p.stop();
    CHECK_FALSE(rig.engine.isPlaying());
    CHECK(rig.engine.positionSeconds() == Approx(1.5).margin(0.05));

    // Playing before the take: playing again after it, from where it was.
    REQUIRE(rig.engine.play().has_value());
    auto again = app::TakePlayback::start(rig.engine, taken, options);
    REQUIRE(again.has_value());
    (*again)->stop();
    CHECK(rig.engine.isPlaying());
    CHECK(rig.engine.positionSeconds() == Approx(1.5).margin(0.1));
    rig.engine.stop();
}


// Studio's part around a watched take: the autosaver is told the project was loaded again, and is not run while it plays.
TEST_CASE("Watching a take leaves autosave writing the person's edit", "[take][playback][autosave]") {
    Rig rig;
    Stage stage(rig.project.path);
    stage.engine.update(stage.clock.tick());
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "before-the-edit"));
    REQUIRE(recorder.has_value());
    for (int f = 0; f < 30; ++f) {
        stage.step();
    }
    REQUIRE((*recorder)->stop().has_value());

    app::Autosaver saver(rig.engine, rig.dir / "prefs");
    app::Autosaver::Conditions c;
    c.enabled = true;
    const auto autosave = [&](double at) {
        c.now = at;
        saver.service(c);
        saver.flush();
    };
    autosave(0.0); // watching the project from its first look, as Studio's does
    params::IParameter* knob = rig.engine.params().find(rig.project.knob);
    REQUIRE(knob != nullptr);
    const float edit = knob->baseComponent(0) + 0.25f;
    knob->setBaseComponent(0, edit);
    rig.engine.bumpProjectRevision();

    double now = 100.0;
    app::TakePlaybackOptions options;
    options.now = [&] { return now; };
    options.output = audio::AudioPlayer::Output::Pulled;
    auto playback = app::TakePlayback::start(rig.engine, rig.dir / "takes" / "before-the-edit", options);
    INFO((playback ? std::string() : playback.error().message));
    REQUIRE(playback.has_value());
    saver.adopt();
    (*playback)->stop();
    saver.adopt();

    CHECK(rig.engine.revisions().dirty());
    CHECK(rig.engine.params().find(rig.project.knob)->baseComponent(0) == Approx(edit)); // still in the engine
    // The first look after it may find that something was written meanwhile and start the interval again.
    autosave(400.0);
    autosave(800.0);
    app::Engine reopened(app::EngineMode::Offline);
    REQUIRE(reopened.loadProject(rig.project.path).has_value());
    CHECK(reopened.params().find(rig.project.knob)->baseComponent(0) == Approx(edit));
}

TEST_CASE("Watching a take leaves live input on or off as it was", "[take][playback]") {
    Rig rig;
    Stage stage(rig.project.path);
    stage.engine.update(stage.clock.tick());
    auto recorder = app::TakeRecorder::start(stage.engine, stage.options(rig.dir, "live"));
    REQUIRE(recorder.has_value());
    for (int f = 0; f < 30; ++f) {
        stage.step();
    }
    REQUIRE((*recorder)->stop().has_value());

    app::Engine studio{app::EngineMode::Live}; // no device is opened: live control off, no input asked for
    studio.setLiveControl(false);
    REQUIRE(studio.loadProject(rig.project.path).has_value());
    const bool before = GENERATE(false, true);
    INFO("live input on before: " << before);
    REQUIRE(studio.setLiveSonic(before).has_value());
    app::TakePlaybackOptions options;
    options.output = audio::AudioPlayer::Output::Pulled;
    auto playback = app::TakePlayback::start(studio, rig.dir / "takes" / "live", options);
    INFO((playback ? std::string() : playback.error().message));
    REQUIRE(playback.has_value());
    (*playback)->stop();
    CHECK(studio.liveSonic() == before);
    CHECK_FALSE(studio.liveSonicFromEdit());
    CHECK_FALSE(studio.hasLiveInput());
}
