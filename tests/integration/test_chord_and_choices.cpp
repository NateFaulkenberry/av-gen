// ADR-3421 in the engine: chord.* follows a song's notes, a keyboard and a take; a palette chosen by it and a random source
// that chooses among steps show the same played, scrubbed, at another frame rate, in the editor and in a take. No MIDI port
// or sound device is opened.

#include "app/engine.hpp"
#include "app/take_player.hpp"
#include "app/take_recorder.hpp"
#include "audio/audio_file.hpp"
#include "control/midi.hpp"
#include "core/time.hpp"
#include "support/synth.hpp"
#include "support/temp_dir.hpp"
#include "take/replay_input.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace avgen;
using Catch::Approx;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct Chord {
    double from;
    double to;
    std::vector<int> keys;
};

// A MIDI file at 120 beats a minute: 960 ticks a second.
void writeNotes(const fs::path& at, const std::vector<Chord>& chords) {
    std::multimap<std::uint32_t, std::array<std::uint8_t, 3>> events;
    for (const Chord& c : chords) {
        for (const int k : c.keys) {
            events.insert({static_cast<std::uint32_t>(c.from * 960.0), {0x90, static_cast<std::uint8_t>(k), 90}});
            events.insert({static_cast<std::uint32_t>(c.to * 960.0), {0x80, static_cast<std::uint8_t>(k), 0}});
        }
    }
    std::string track;
    std::uint32_t last = 0;
    for (const auto& [tick, bytes] : events) {
        const std::uint32_t d = tick - last;
        last = tick;
        for (int shift = 21; shift > 0; shift -= 7) {
            if (d >> shift != 0) {
                track += static_cast<char>((d >> shift & 0x7F) | 0x80);
            }
        }
        track += static_cast<char>(d & 0x7F);
        track.append(bytes.begin(), bytes.end());
    }
    track += std::string("\0\xFF\x2F\0", 4);
    std::string file("MThd\0\0\0\6\0\0\0\1\1\xE0MTrk", 18);
    for (int shift = 24; shift >= 0; shift -= 8) {
        file += static_cast<char>(track.size() >> shift & 0xFF);
    }
    std::ofstream(at, std::ios::binary) << file << track;
}

fs::path folder(const std::string& name) {
    const fs::path dir = testsupport::processTempDir() / ("chord_choices_" + name);
    fs::remove_all(dir);
    fs::create_directories(dir);
    std::ofstream(dir / "room.scene.json") << R"({ "format": "avgen-scene", "version": 1, "name": "room",
      "nodes": [ { "name": "room", "kind": "sdf", "sdf": { "tree": { "root": { "kind": "box", "size": [1, 1, 1] } } } } ] })";
    return dir;
}

// Colours made up here: a note's state is as red as it is high.
json chordPalette() {
    json states = json::array();
    for (int note = 0; note < 12; ++note) {
        states.push_back({{"name", "note " + std::to_string(note)}, {"colors", {{"wall", {note / 11.0, 0.2, 0.5}}}}});
    }
    return {{"states", states},
            {"bindings", {{{"role", "wall"}, {"target", "sdf/room/material/baseColor"}}}},
            {"selector", {{"select", 0}, {"transition", 0.6}}}};
}

json project() {
    return json::parse(R"({
      "format": "avgen-project", "version": 4, "app": { "name": "avgen", "version": "0.1.0" },
      "assets": { "scene": { "kind": "composition", "path": "room.scene.json" } },
      "render": { "fps": 60 } })");
}

// Every four beats another of five, over a second.
json choosing() {
    return json::array({{{"kind", "lfo"}, {"name", "every"}, {"settings", {{"shape", "square"}}},
                         {"parameters", {{"beatSync", true}, {"beatsPerCycle", 4.0}, {"pulseWidth", 0.1}}}},
                        {{"kind", "random"}, {"name", "world"},
                         {"settings", {{"trigger", "lfo.every"}, {"seed", 4}, {"steps", 5}, {"start", 2}, {"fadeSeconds", 1.0}}}}});
}

fs::path write(const fs::path& dir, json doc, double seconds) {
    if (seconds > 0.0) {
        const auto clicks = testsupport::clickTrack(120.0f, 44100, static_cast<std::size_t>(seconds * 44100.0));
        auto file = audio::AudioFile::fromInterleaved(testsupport::interleave(clicks, 2), 2, 44100);
        REQUIRE(file.writeWav(dir / "clicks.wav").has_value());
        doc["assets"]["audio"] = {{"path", "clicks.wav"}};
    }
    std::ofstream(dir / "project.json") << doc.dump(1);
    return dir / "project.json";
}

void load(app::Engine& e, const fs::path& file) {
    const auto r = e.loadProject(file);
    INFO((r ? std::string() : r.error().message));
    REQUIRE(r.has_value());
}

float signal(app::Engine& e, const std::string& name) {
    const auto id = e.signals().find(name);
    INFO(name);
    REQUIRE(id.has_value());
    return e.signals().value(*id);
}

void frame(app::Engine& e, long long k, double fps = 60.0) {
    e.update(FrameTime{static_cast<double>(k) / fps, k == 0 ? 0.0 : 1.0 / fps, static_cast<std::uint64_t>(k)});
}

std::vector<float> chordNow(app::Engine& e) {
    std::vector<float> out;
    for (const char* s : {"chord.root", "chord.minor", "chord.fifth", "chord.confidence"}) {
        out.push_back(signal(e, s));
    }
    return out;
}

float red(app::Engine& e) { return e.params().find("sdf/room/material/baseColor")->finalComponent(0); }

std::vector<float> worlds(app::Engine& e) {
    std::vector<float> out{signal(e, "random.world")};
    for (int k = 0; k < 5; ++k) {
        out.push_back(signal(e, "random.world." + std::to_string(k)));
    }
    return out;
}

bool near(const std::vector<float>& a, const std::vector<float>& b, float by) {
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::abs(a[i] - b[i]) > by) {
            return false;
        }
    }
    return a.size() == b.size();
}

} // namespace

TEST_CASE("chord.* is there in every project and follows a song's notes, the same played and scrubbed", "[chord][engine][seek][adr3421]") {
    const fs::path dir = folder("notes");
    writeNotes(dir / "notes.mid", {{0.5, 2.4, {57, 60, 64}}, {2.5, 2.9, {53, 57, 60}}, {3.0, 3.05, {72}}, {3.5, 5.0, {59, 62, 65}}});
    json doc = project();
    doc["sonic"] = {{"notes", "notes.mid"}};
    const fs::path file = write(dir, doc, 0.0);
    app::Engine played(app::EngineMode::Offline);
    CHECK(played.signals().find("chord.root").has_value());
    load(played, file);
    std::vector<std::vector<float>> at;
    for (long long k = 0; k <= 280; ++k) {
        frame(played, k);
        at.push_back(chordNow(played));
    }
    CHECK(at[20][3] == 0.0f);
    CHECK(at[120][0] == 9.0f); // A minor
    CHECK(at[120][1] == 1.0f);
    CHECK(at[120][2] == 7.0f);
    CHECK(at[205][0] == 5.0f); // F, and not the short note after it
    CHECK(at[205][1] == 0.0f);
    CHECK(at[270][0] == 11.0f); // B diminished
    CHECK(at[270][2] == 6.0f);
    for (const auto mode : {app::EngineMode::Offline, app::EngineMode::Live}) {
        app::Engine scrubbed(mode);
        load(scrubbed, file);
        for (const long long k : {250LL, 45LL, 160LL, 219LL, 0LL, 246LL, 34LL}) {
            INFO("frame " << k << (mode == app::EngineMode::Live ? " in the editor" : ""));
            scrubbed.seekSeconds(static_cast<double>(k) / 60.0);
            frame(scrubbed, k);
            CHECK(chordNow(scrubbed) == at[static_cast<std::size_t>(k)]);
        }
    }
}

TEST_CASE("chord.* hears a keyboard with live input off, and no other signal does", "[chord][engine][midi][adr3421]") {
    const fs::path dir = folder("keys");
    app::Engine engine(app::EngineMode::Live);
    load(engine, write(dir, project(), 0.0));
    REQUIRE_FALSE(engine.liveSonic());
    long long k = 0;
    const auto run = [&](double seconds) { // on the machine's clock, as a keyboard is
        const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (std::chrono::steady_clock::now() < until) {
            frame(engine, k++);
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
    };
    const auto keys = [&](std::uint8_t status) {
        for (const std::uint8_t key : {62, 65, 69}) {
            engine.control().injectMidi(std::array<std::uint8_t, 3>{status, key, static_cast<std::uint8_t>(status == 0x90 ? 100 : 0)});
        }
    };
    run(0.05);
    CHECK_FALSE(engine.chordPlayed());
    keys(0x90);
    run(0.4);
    CHECK(engine.chordPlayed());
    CHECK(signal(engine, "chord.root") == 2.0f); // D minor
    CHECK(signal(engine, "chord.minor") == 1.0f);
    CHECK(signal(engine, "notes.active") == 0.0f);
    keys(0x80);
    run(0.5);
    CHECK(signal(engine, "chord.root") == 2.0f); // it stays
    engine.newProject();
    run(0.05);
    CHECK(signal(engine, "chord.confidence") == 0.0f);
}

TEST_CASE("a palette that the chord chooses is as far through its fade scrubbed as played", "[chord][palette][engine][seek][adr3421]") {
    const fs::path dir = folder("palette");
    writeNotes(dir / "notes.mid", {{0.5, 2.0, {57, 60, 64}}, {2.0, 3.0, {53, 57, 60}}, {3.0, 5.0, {59, 62, 66}}});
    json doc = project();
    doc["sonic"] = {{"notes", "notes.mid"}};
    doc["palette"] = chordPalette();
    doc["routes"] = {{{"source", "chord.root"}, {"target", "palette/select"}, {"op", "replace"}, {"amount", 1.0}}};
    for (const double song : {6.0, 0.0}) {
        const fs::path file = write(dir, doc, song);
        app::Engine played(app::EngineMode::Offline);
        load(played, file);
        std::vector<float> at;
        for (long long k = 0; k <= 280; ++k) {
            frame(played, k);
            at.push_back(red(played));
        }
        CHECK(at[110] == Approx(9.0 / 11.0).margin(1e-3));
        CHECK(at[175] == Approx(5.0 / 11.0).margin(1e-3));
        CHECK(at[140] < at[122] - 0.02f); // on its way
        CHECK(at[140] > at[175] + 0.02f);
        for (const auto mode : {app::EngineMode::Offline, app::EngineMode::Live}) {
            app::Engine scrubbed(mode);
            load(scrubbed, file);
            for (const long long k : {140LL, 50LL, 200LL, 132LL, 260LL, 36LL}) {
                INFO("frame " << k << (mode == app::EngineMode::Live ? " in the editor" : "") << (song > 0.0 ? " with a song" : ""));
                scrubbed.seekSeconds(static_cast<double>(k) / 60.0);
                frame(scrubbed, k);
                CHECK(red(scrubbed) == Approx(at[static_cast<std::size_t>(k)]).margin(1e-3));
            }
        }
    }
}

TEST_CASE("a source that chooses is on the same choice, as far through its fade, scrubbed and at another frame rate",
          "[random][engine][seek][adr3421]") {
    const fs::path dir = folder("choices");
    json doc = project();
    doc["sources"] = choosing();
    doc["transport"] = {{"tempo", {{"bpm", 120.0}, {"source", "user"}, {"anchor", 0.0}}}};
    for (const double song : {24.0, 0.0}) {
        const fs::path file = write(dir, doc, song);
        app::Engine played(app::EngineMode::Offline);
        load(played, file);
        std::vector<std::vector<float>> at;
        int changes = 0;
        for (long long k = 0; k <= 1200; ++k) {
            frame(played, k);
            at.push_back(worlds(played));
            changes += k > 0 && at[static_cast<std::size_t>(k)][0] != at[static_cast<std::size_t>(k - 1)][0] ? 1 : 0;
        }
        CHECK(at[60] == std::vector<float>{0.5f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f}); // its start
        CHECK(changes >= 8);
        for (const auto mode : {app::EngineMode::Offline, app::EngineMode::Live}) {
            app::Engine scrubbed(mode);
            load(scrubbed, file);
            for (const long long k : {1100LL, 150LL, 700LL, 725LL, 270LL, 60LL, 1180LL}) {
                INFO("frame " << k << (mode == app::EngineMode::Live ? " in the editor" : "") << (song > 0.0 ? " with a song" : ""));
                scrubbed.seekSeconds(static_cast<double>(k) / 60.0);
                frame(scrubbed, k);
                CHECK(near(worlds(scrubbed), at[static_cast<std::size_t>(k)], 0.03f)); // within a frame of the fade
            }
        }
        app::Engine slower(app::EngineMode::Offline);
        load(slower, file);
        for (long long k = 0; k <= 480; ++k) {
            frame(slower, k, 24.0);
            if (k % 24 == 12) {
                INFO("second " << static_cast<double>(k) / 24.0);
                CHECK(near(worlds(slower), at[static_cast<std::size_t>(k * 5 / 2)], 0.08f));
            }
        }
    }
}

TEST_CASE("a take goes on from the choice it was started on, in the middle of a fade", "[random][engine][take][adr3421]") {
    const fs::path dir = folder("take");
    json doc = project();
    doc["sonic"] = {{"live", true}};
    doc["sources"] = json::array({{{"kind", "macro"}, {"name", "knobs"}, {"settings", {{"knobs", {{{"name", "next"}, {"default", 0.0}}}}}}},
                                  {{"kind", "random"}, {"name", "world"},
                                   {"settings", {{"trigger", "macro.next"}, {"seed", 9}, {"steps", 5}, {"start", 1}, {"fadeSeconds", 1.0}}}}});
    doc["performControls"] = {{{"parameter", "macros/next"}, {"label", "Next"}, {"as", "button"}}};
    const fs::path file = write(dir, doc, 0.0);
    std::uint64_t host = 1'000'000'000ull;
    std::vector<std::vector<float>> live;
    constexpr int kFrames = 360;
    {
        app::Engine engine(app::EngineMode::Live);
        load(engine, file);
        double t = 0.0;
        app::TakeRecorder* recording = nullptr;
        const auto press = [&](float v) {
            engine.params().find("macros/next")->setBaseComponent(0, v);
            if (recording != nullptr) {
                recording->moved("macros/next", std::array<float, 1>{v});
            }
        };
        const auto step = [&](int f, int every) {
            if (f % every == 10) {
                press(1.0f);
            } else if (f % every == 16) {
                press(0.0f);
            }
            t += 1.0 / 60.0;
            host += 16'666'667ull;
            engine.update(FrameTime{t, 1.0 / 60.0, static_cast<std::uint64_t>(t * 60.0)});
        };
        for (int f = 0; f < 200; ++f) { // a past that no playback knows of, and the last fade is under way
            step(f, 40);
        }
        const std::vector<float> then = worlds(engine);
        engine.seekSeconds(0.0); // a live set has no song to count from: a jump leaves the choice alone
        step(201, 40);
        CHECK(worlds(engine)[0] == then[0]);
        app::TakeRecorderOptions o;
        o.name = "night";
        o.now = [&] { return host; };
        o.startThread = false;
        auto recorder = app::TakeRecorder::start(engine, o);
        INFO((recorder ? std::string() : recorder.error().message));
        REQUIRE(recorder.has_value());
        recording = recorder->get();
        live.push_back(worlds(engine));
        CHECK(live[0][0] != 0.25f);
        for (int f = 1; f <= kFrames; ++f) {
            step(f, 75);
            live.push_back(worlds(engine));
        }
        REQUIRE((*recorder)->stop().has_value());
    }
    for (const std::uint32_t rate : {60u, 30u}) {
        app::Engine engine(app::EngineMode::Offline);
        load(engine, file);
        app::TakePlayerOptions o;
        o.rate = {rate, 1};
        auto player = app::TakePlayer::open(engine, dir / "takes" / "night", o);
        INFO((player ? std::string() : player.error().message));
        REQUIRE(player.has_value());
        const int step = static_cast<int>(60u / rate);
        int wrong = 0;
        for (int f = 0; f + 6 < kFrames; f += step) {
            REQUIRE((*player)->seek(static_cast<std::uint64_t>(f / step)).has_value());
            const auto now = worlds(engine);
            bool found = false; // within three frames of the night
            for (int d = -3; d <= 3 && !found; ++d) {
                found = near(live[static_cast<std::size_t>(std::clamp(f + d, 0, kFrames))], now, 0.04f);
            }
            wrong += found ? 0 : 1;
        }
        INFO("at " << rate << " a second");
        CHECK(wrong == 0);
        REQUIRE((*player)->seek(0).has_value());
        CHECK(near(worlds(engine), live[0], 0.04f));
    }
}

TEST_CASE("the palette and the project's own controls are blocks an edit writes whole, keeps and refuses", "[palette][perform][engine][adr3421]") {
    const fs::path dir = folder("blocks");
    app::Engine engine(app::EngineMode::Offline);
    load(engine, write(dir, project(), 0.0));
    CHECK(engine.performControls().empty());
    CHECK_FALSE(engine.projectDocument(dir / "project.json").contains("performControls"));
    const json controls = json::parse(R"([ { "parameter": "palette/select", "label": "Colours", "as": "choices",
        "choices": [ { "name": "Low", "value": 0 }, { "name": "High", "value": 11 } ] },
      { "parameter": "palette/transition", "label": "Fade", "as": "slider" } ])");
    CHECK_FALSE(engine.applyProjectBlocks({{"performControls", controls}}).has_value()); // nothing there to move yet
    REQUIRE(engine.applyProjectBlocks({{"palette", chordPalette()}}).has_value());
    REQUIRE(engine.applyProjectBlocks({{"performControls", controls}}).has_value());
    engine.params().find("palette/select")->setBaseComponent(0, 11.0f);
    frame(engine, 0);
    CHECK(red(engine) == Approx(1.0f));
    CHECK(engine.projectBlock("palette").at("selector").at("select") == 11);
    REQUIRE(engine.saveProject(dir / "saved.json").has_value());
    app::Engine again(app::EngineMode::Offline);
    load(again, dir / "saved.json");
    CHECK(again.projectBlock("performControls") == controls);
    CHECK(again.projectBlock("palette") == engine.projectBlock("palette"));
    for (const char* bad : {R"([{"parameter": "palette/select"}])", R"([{"parameter": "palette/select", "label": "x", "as": "knob"}])",
                            R"([{"parameter": "palette/select", "label": "x", "as": "choices"}])",
                            R"([{"parameter": "palette/select", "label": "x", "colour": 1}])",
                            R"([{"parameter": "sdf/room/material/baseColor", "label": "x"}])",
                            R"([{"parameter": "palette/select", "label": "x"}, {"parameter": "palette/select", "label": "y"}])"}) {
        INFO(bad);
        CHECK_FALSE(again.applyProjectBlocks({{"performControls", json::parse(bad)}}).has_value());
        CHECK(again.projectBlock("performControls") == controls);
    }
    REQUIRE(again.applyProjectBlocks({{"palette", json()}, {"performControls", json()}}).has_value());
    CHECK(again.params().find("palette/select") == nullptr);
    CHECK(again.projectBlock("performControls").is_null());
    again.newProject();
    CHECK(again.performControls().empty());
}
