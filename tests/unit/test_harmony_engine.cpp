// ADR-3397 in the engine: a project's harmony follows the notes of its MIDI file, a take and a live keyboard, and lands
// on the same colours played, scrubbed and rendered. No MIDI port or sound device is opened.

#include "app/engine.hpp"
#include "app/take_player.hpp"
#include "app/take_recorder.hpp"
#include "control/midi.hpp"
#include "core/time.hpp"
#include "params/timeline.hpp"
#include "params/harmony_palette.hpp"
#include "support/temp_dir.hpp"
#include "take/replay_input.hpp"
#include "take/take_writer.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <glm/glm.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace avgen;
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

const std::vector<int> kAm{57, 60, 64}, kF{53, 57, 60}, kFSharp{54, 58, 61};

struct Made {
    fs::path dir;
    fs::path project;
};

Made make(bool withNotes, const std::function<void(json&)>& change = {}) {
    static int serial = 0;
    Made m;
    m.dir = testsupport::processTempDir() / ("harmony_engine" + std::to_string(++serial));
    fs::remove_all(m.dir);
    fs::create_directories(m.dir);
    std::ofstream(m.dir / "room.scene.json") << R"({ "format": "avgen-scene", "version": 1, "name": "room",
      "nodes": [ { "name": "room", "kind": "sdf", "sdf": { "tree": { "root": { "kind": "box", "size": [1, 1, 1] } } } } ] })";
    json project = json::parse(R"({
      "format": "avgen-project", "version": 4, "app": { "name": "avgen", "version": "0.1.0" },
      "assets": { "scene": { "kind": "composition", "path": "room.scene.json" } },
      "render": { "fps": 60 },
      "palette": { "states": [ { "name": "s", "colors": { "haze": [0.5, 0.5, 0.5] } } ],
                   "bindings": [ { "role": "haze", "target": "sdf/room/material/emissiveColor" } ] },
      "harmony": { "wheels": [ { "builtIn": "semitones" }, { "builtIn": "warm" } ],
                   "transition": 0.5, "hold": 0.2, "wheelTransition": 0.5,
                   "bindings": [ { "color": "root", "target": "sdf/room/material/baseColor" },
                                 { "color": "fifth", "target": "palette/role/haze" } ] } })");
    if (withNotes) {
        writeNotes(m.dir / "notes.mid", {{0.5, 2.4, kAm}, {2.5, 2.9, kF}, {3.0, 3.05, {72}}, {3.5, 5.0, kFSharp}});
        project["sonic"] = {{"notes", "notes.mid"}};
    }
    if (change) {
        change(project);
    }
    m.project = m.dir / "project.json";
    std::ofstream(m.project) << project.dump(1);
    return m;
}

glm::vec3 final3(app::Engine& e, const std::string& path) {
    const auto* p = e.params().find(path);
    INFO(path);
    REQUIRE(p != nullptr);
    REQUIRE(p->componentCount() >= 3);
    return {p->finalComponent(0), p->finalComponent(1), p->finalComponent(2)};
}

float signal(app::Engine& e, const std::string& name) {
    const auto id = e.signals().find(name);
    INFO(name);
    REQUIRE(id.has_value());
    return e.signals().value(*id);
}

void frame(app::Engine& e, long long k) {
    e.update(FrameTime{static_cast<double>(k) / 60.0, k == 0 ? 0.0 : 1.0 / 60.0, static_cast<std::uint64_t>(k)});
}

// All that the harmony shows.
std::array<glm::vec3, 5> shown(app::Engine& e) {
    return {final3(e, "harmony/root"), final3(e, "harmony/third"), final3(e, "harmony/fifth"),
            final3(e, "sdf/room/material/baseColor"), final3(e, "sdf/room/material/emissiveColor")};
}

bool near(const glm::vec3& a, const glm::vec3& b) { return glm::length(a - b) < 1e-3f; }

void midi(app::Engine& e, std::uint8_t status, int key) {
    const std::array<std::uint8_t, 3> bytes{status, static_cast<std::uint8_t>(key),
                                            static_cast<std::uint8_t>(status == 0x80 ? 0 : 100)};
    e.control().injectMidi(bytes);
}

// Plays on the machine's clock, as a keyboard does.
struct Stage {
    app::Engine& engine;
    long long k = 0;
    void run(double seconds) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (std::chrono::steady_clock::now() < until) {
            frame(engine, k++);
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
    }
    void down(const std::vector<int>& keys) {
        for (const int key : keys) {
            midi(engine, 0x90, key);
        }
    }
    void up(const std::vector<int>& keys) {
        for (const int key : keys) {
            midi(engine, 0x80, key);
        }
    }
};

glm::vec3 wheelColor(const char* id, int k) { return params::builtInWheel(id)->colors[static_cast<std::size_t>(k)]; }

} // namespace

TEST_CASE("A song's notes colour the scene, the same played, scrubbed and rendered from the middle",
          "[harmony][engine][seek][adr3397]") {
    const Made made = make(true, [](json& p) {
        // The timeline turns the wheel over at 4 s.
        p["timeline"] = {{"tracks",
                          {{{"target", "harmony/wheel"},
                            {"keys", {{{"time", 0.0}, {"value", 0.0}, {"interp", "step"}}, {{"time", 4.0}, {"value", 1.0}},
                                      {{"time", 6.0}, {"value", 1.0}}}}}}}};
    });
    app::Engine played{app::EngineMode::Offline};
    REQUIRE(played.loadProject(made.project).has_value());
    std::vector<std::array<glm::vec3, 5>> frames;
    for (long long k = 0; k <= 320; ++k) {
        frame(played, k);
        frames.push_back(shown(played));
        if (k == 120) {
            CHECK(signal(played, "chord.root") == 9.0f);
            CHECK(signal(played, "chord.minor") == 1.0f);
        }
    }
    CHECK(near(frames[20][0], wheelColor("semitones", 0))); // before the first note
    CHECK(near(frames[120][0], wheelColor("semitones", 9))); // A minor
    CHECK(near(frames[120][1], wheelColor("semitones", 0)));
    CHECK(near(frames[120][2], wheelColor("semitones", 4)));
    CHECK(near(frames[120][3], frames[120][0])); // the target
    CHECK(near(frames[120][4], frames[120][2])); // and the palette's role
    CHECK(near(frames[205][0], wheelColor("semitones", 5))); // F, not the short note after it
    CHECK(near(frames[318][0], wheelColor("warm", 6)));      // F sharp, on the other wheel

    app::Engine scrubbed{app::EngineMode::Offline};
    REQUIRE(scrubbed.loadProject(made.project).has_value());
    for (const long long k : {250LL, 45LL, 160LL, 219LL, 0LL, 246LL, 34LL}) {
        INFO("frame " << k);
        scrubbed.seekSeconds(static_cast<double>(k) / 60.0);
        frame(scrubbed, k);
        const auto now = shown(scrubbed);
        for (std::size_t i = 0; i < now.size(); ++i) {
            CHECK(now[i] == frames[static_cast<std::size_t>(k)][i]);
        }
        frame(scrubbed, k + 1); // and it plays on alike
        CHECK(shown(scrubbed) == frames[static_cast<std::size_t>(k) + 1]);
    }
}

TEST_CASE("A wheel that a look picker chooses is the same played and scrubbed", "[harmony][looks][engine][seek][adr3392][adr3397]") {
    const Made m = make(true, [](json& project) {
        project["lookPickers"] = json::parse(R"([ { "name": "main", "seed": 3, "transition": 0.0, "minHold": 0.0, "every": 1.0,
          "slots": [ { "name": "wheel", "kind": "values", "parameter": "harmony/wheel",
                       "options": [ { "name": "one", "value": 0 }, { "name": "two", "value": 1 } ] } ],
          "start": { "wheel": "one" } } ])");
    });
    app::Engine played(app::EngineMode::Offline);
    REQUIRE(played.loadProject(m.project).has_value());
    std::map<long long, std::array<glm::vec3, 5>> at;
    std::map<long long, float> wheel;
    for (long long k = 0; k <= 290; ++k) {
        frame(played, k);
        at[k] = shown(played);
        wheel[k] = played.params().find("harmony/wheel")->finalComponent(0);
    }
    CHECK(wheel[30] != wheel[90]); // the picker does change it
    app::Engine scrubbed(app::EngineMode::Offline);
    REQUIRE(scrubbed.loadProject(m.project).has_value());
    // The wheels glide for half a second after each whole second: most of these are inside a glide.
    for (const long long k : {75LL, 250LL, 66LL, 130LL, 110LL, 190LL, 290LL, 62LL}) {
        INFO("frame " << k);
        scrubbed.seekSeconds(static_cast<double>(k) / 60.0);
        frame(scrubbed, k);
        CHECK(scrubbed.params().find("harmony/wheel")->finalComponent(0) == wheel[k]);
        const auto now = shown(scrubbed);
        for (std::size_t i = 0; i < now.size(); ++i) {
            INFO("colour " << i);
            CHECK(near(now[i], at[k][i]));
        }
    }
}

TEST_CASE("A keyboard colours the scene with live input off, and wins over the song while a key is held",
          "[harmony][engine][midi][adr3397]") {
    const bool song = GENERATE(false, true);
    const Made made = make(song);
    app::Engine engine{app::EngineMode::Live};
    REQUIRE(engine.loadProject(made.project).has_value());
    REQUIRE_FALSE(engine.liveSonic());
    if (song) {
        engine.seekSeconds(1.5); // A minor sounds in the song, and it stands there
    }
    Stage stage{engine};
    stage.run(0.1);
    stage.down({62, 66, 69}); // D
    stage.run(0.9);
    CHECK(near(final3(engine, "harmony/root"), wheelColor("semitones", 2)));
    CHECK(near(final3(engine, "sdf/room/material/baseColor"), wheelColor("semitones", 2)));
    CHECK(signal(engine, "notes.class.2") > 0.5f);
    CHECK(signal(engine, "notes.active") == 3.0f);
    CHECK(signal(engine, "chord.root") == 2.0f);
    stage.up({62, 66, 69});
    stage.run(0.1);
    if (!song) {
        CHECK(signal(engine, "notes.class.2") == 0.0f);
        stage.run(0.8);
        CHECK(near(final3(engine, "harmony/root"), wheelColor("semitones", 2))); // it stays
        CHECK(engine.applyProjectBlocks({{"harmony", nullptr}}).has_value());
        stage.run(0.05);
        CHECK(engine.params().find("harmony/wheel") == nullptr);
        CHECK(signal(engine, "harmony.root.r") == 0.0f);
        stage.down({62});
        stage.run(0.05);
        CHECK(signal(engine, "notes.class.2") == 0.0f); // nothing listens any more
    }
}

TEST_CASE("What a keyboard colours is not saved and is no edit", "[harmony][engine][adr3397]") {
    const Made made = make(false);
    app::Engine engine{app::EngineMode::Live};
    REQUIRE(engine.loadProject(made.project).has_value());
    Stage stage{engine};
    stage.run(0.05);
    const fs::path before = made.dir / "before.json", after = made.dir / "after.json";
    REQUIRE(engine.writeProjectCopy(before).has_value());
    const json block = engine.projectBlock("harmony");
    REQUIRE(block.is_object());
    const auto revision = engine.revisions().project;
    stage.down(kFSharp);
    stage.run(0.8);
    REQUIRE(near(final3(engine, "harmony/root"), wheelColor("semitones", 6)));
    CHECK(engine.revisions().project == revision);
    CHECK(engine.projectBlock("harmony") == block);
    REQUIRE(engine.writeProjectCopy(after).has_value());
    const auto read = [](const fs::path& p) {
        std::ifstream in(p);
        return json::parse(in);
    };
    CHECK(read(before) == read(after));
}

TEST_CASE("The harmony is kept by a save, a new scene and its own round trip", "[harmony][engine][adr3397]") {
    const Made made = make(false);
    app::Engine engine{app::EngineMode::Offline};
    REQUIRE(engine.loadProject(made.project).has_value());
    REQUIRE(engine.params().find("harmony/wheel") != nullptr);
    engine.params().find("harmony/wheel")->setBaseComponent(0, 1.0f);
    engine.params().find("harmony/hold")->setBaseComponent(0, 0.75f);
    const json block = engine.projectBlock("harmony");
    CHECK(block.at("wheel") == 1);
    CHECK(block.at("hold") == 0.75);
    REQUIRE(engine.saveProject(made.dir / "saved.json").has_value());
    app::Engine again{app::EngineMode::Offline};
    REQUIRE(again.loadProject(made.dir / "saved.json").has_value());
    CHECK(again.projectBlock("harmony") == block);
    CHECK(again.params().find("harmony/wheel")->baseComponent(0) == 1.0f);
    frame(again, 0);
    CHECK(near(final3(again, "harmony/root"), wheelColor("warm", 0)));

    // An edit that is refused leaves it as it was; one that is undone puts it back.
    json bad = block;
    bad["wheels"] = json::array();
    CHECK_FALSE(again.applyProjectBlocks({{"harmony", bad}}).has_value());
    CHECK(again.projectBlock("harmony") == block);
    REQUIRE(again.applyProjectBlocks({{"harmony", nullptr}}).has_value());
    CHECK(again.projectBlock("harmony").is_null());
    REQUIRE(again.applyProjectBlocks({{"harmony", block}}).has_value());
    CHECK(again.projectBlock("harmony") == block);
    again.newProject();
    CHECK(again.projectBlock("harmony").is_null());
    CHECK(again.params().find("harmony/wheel") == nullptr);
}

TEST_CASE("A take colours the scene as it was played, the same after a seek", "[harmony][engine][take][adr3397]") {
    const Made made = make(false);
    take::TakeWriterOptions o;
    o.takesDir = made.dir / "takes";
    o.name = "chords";
    o.startHostNs = take::kReplayOriginNs;
    o.setup = {{"devices", {{{"id", "test:keys"}, {"name", "Test keys"}}}}, {"sources", json::array()}, {"liveSonic", false}};
    o.startThread = false;
    auto writer = take::TakeWriter::create(o);
    REQUIRE(writer.has_value());
    const auto play = [&](double at, std::uint8_t status, const std::vector<int>& keys) {
        for (const int key : keys) {
            take::TakeEvent e;
            e.kind = take::TakeEventKind::Midi;
            e.hostNs = take::kReplayOriginNs + static_cast<std::uint64_t>(at * 1e9);
            e.midi.kind = status == 0x90 ? control::MidiKind::NoteOn : control::MidiKind::NoteOff;
            e.midi.data1 = static_cast<std::uint8_t>(key);
            e.midi.data2 = status == 0x90 ? 100 : 0;
            e.midi.device = 0;
            REQUIRE((*writer)->event(e));
        }
    };
    play(0.30, 0x90, kAm);
    play(1.20, 0x80, kAm);
    play(1.25, 0x90, kF);
    play(1.26, 0x80, kF); // gone within the frame
    (*writer)->service();
    REQUIRE((*writer)->stop(take::kReplayOriginNs + 2'500'000'000ull).has_value());

    app::Engine engine{app::EngineMode::Offline};
    REQUIRE(engine.loadProject(made.project).has_value());
    auto player = app::TakePlayer::open(engine, made.dir / "takes" / "chords", {});
    INFO((player ? std::string() : player.error().message));
    REQUIRE(player.has_value());
    std::vector<std::array<glm::vec3, 5>> frames;
    for (std::uint64_t f = 0; f < 140; ++f) {
        REQUIRE((*player)->seek(f).has_value());
        frames.push_back(shown(engine));
    }
    CHECK(near(frames[70][0], wheelColor("semitones", 9)));
    CHECK(near(frames[130][0], wheelColor("semitones", 5)));
    REQUIRE((*player)->seek(50).has_value());
    CHECK(shown(engine) == frames[50]);
}
