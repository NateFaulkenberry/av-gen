// ADR-3392: the look pickers in the engine. The claim of the song's record is the one thing worth most here: a play, a
// scrub and a render at another frame rate show the same looks and are the same way through each fade.

#include "app/engine.hpp"
#include "app/take_player.hpp"
#include "app/take_recorder.hpp"
#include "audio/audio_file.hpp"
#include "control/control_map.hpp"
#include "core/time.hpp"
#include "support/synth.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <filesystem>
#include <fstream>
#include <set>

using namespace avgen;
using Catch::Approx;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kRate = 44100;
constexpr double kSeconds = 24.0;

fs::path folder(const std::string& name) {
    const fs::path dir = testsupport::processTempDir() / ("look_pickers_" + name);
    fs::remove_all(dir);
    fs::create_directories(dir / "shaders");
    for (const char* layer : {"a", "b", "c", "d"}) {
        std::ofstream(dir / "shaders" / (std::string(layer) + ".wgsl"))
            << "/*{ \"INPUTS\": [{\"NAME\": \"twist\", \"TYPE\": \"float\", \"DEFAULT\": 0.0, \"MIN\": 0.0, \"MAX\": 1.0}] }*/\n"
               "fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> { return vec4<f32>(uv, inputs.twist, 1.0); }\n";
    }
    std::ofstream(dir / "room.scene.json") << R"({ "format": "avgen-scene", "version": 1, "name": "room",
      "nodes": [ { "name": "room", "kind": "sdf", "sdf": { "tree": { "root": { "kind": "box", "size": [1, 1, 1] } } } } ] })";
    return dir;
}

json pickerBlock() {
    return json::parse(R"([ { "name": "main", "seed": 5, "transition": 0.8, "minHold": 1.2, "noRepeat": 24,
      "triggers": [ { "signal": "beat.pulse" } ], "energy": { "signal": "audio.rms", "bias": 0.4 },
      "slots": [
        { "name": "world", "kind": "layers", "options": [ { "layer": "a", "energy": 0.1 }, { "layer": "b" }, { "layer": "c", "energy": 0.9 }, { "layer": "d" } ] },
        { "name": "colour", "kind": "values", "parameter": "palette/select",
          "options": [ { "name": "red", "value": 0 }, { "name": "green", "value": 1 }, { "name": "blue", "value": 2 } ] },
        { "name": "twist", "kind": "range", "parameter": "shader/a/twist", "min": 0.0, "max": 1.0 } ],
      "start": { "world": "a", "colour": "red", "twist": 0.5 },
      "favourites": [ { "name": "opening", "look": { "world": "d", "colour": "blue", "twist": 0.1 } } ] } ])");
}

json projectJson(json pickers = pickerBlock()) {
    json doc = json::parse(R"({
      "format": "avgen-project", "version": 4, "app": { "name": "avgen", "version": "0.1.0" },
      "assets": { "scene": { "kind": "composition", "path": "room.scene.json" } },
      "render": { "fps": 60 },
      "shaders": [ { "name": "a", "path": "shaders/a.wgsl", "stage": "background", "enabled": true },
                   { "name": "b", "path": "shaders/b.wgsl", "stage": "background", "enabled": true },
                   { "name": "c", "path": "shaders/c.wgsl", "stage": "post", "enabled": true },
                   { "name": "d", "path": "shaders/d.wgsl", "stage": "background", "enabled": true } ],
      "palette": {
        "states": [ { "name": "red",   "colors": { "wall": [0.8, 0.05, 0.05] } },
                    { "name": "green", "colors": { "wall": [0.05, 0.7, 0.1] } },
                    { "name": "blue",  "colors": { "wall": [0.05, 0.1, 0.9] } } ],
        "bindings": [ { "role": "wall", "target": "sdf/room/material/baseColor" } ],
        "selector": { "select": 0, "transition": 1.0 } } })");
    doc["lookPickers"] = std::move(pickers);
    return doc;
}

fs::path write(const fs::path& dir, json doc, bool song, const std::string& name = "project.json") {
    if (song) {
        const auto clicks = testsupport::clickTrack(120.0f, kRate, static_cast<std::size_t>(kSeconds * kRate));
        auto file = audio::AudioFile::fromInterleaved(testsupport::interleave(clicks, 2), 2, kRate);
        REQUIRE(file.writeWav(dir / "clicks.wav").has_value());
        doc["assets"]["audio"] = {{"path", "clicks.wav"}};
    }
    std::ofstream(dir / name) << doc.dump(1);
    return dir / name;
}

struct Rig {
    app::Engine engine;
    double at = 0.0;
    std::uint64_t index = 0;
    explicit Rig(const fs::path& project, app::EngineMode mode = app::EngineMode::Offline) : engine(mode) {
        const auto r = engine.loadProject(project);
        INFO((r ? std::string() : r.error().message));
        REQUIRE(r.has_value());
    }
    void frame(double time, double dt) {
        at = time;
        engine.update(FrameTime{time, dt, index++});
    }
    void play(double to, double fps) {
        const auto last = static_cast<long long>(std::llround(to * fps));
        for (long long k = index == 0 ? 0 : std::llround(at * fps) + 1; k <= last; ++k) {
            frame(static_cast<double>(k) / fps, k == 0 ? 0.0 : 1.0 / fps);
        }
    }
    void seek(double time) {
        engine.seekSeconds(time);
        frame(time, 0.0);
    }
    float value(const std::string& path, std::size_t c = 0) {
        const auto* p = engine.params().find(path);
        INFO(path);
        REQUIRE(p != nullptr);
        return p->finalComponent(c);
    }
    // Everything the picker moves.
    std::vector<float> shown() {
        std::vector<float> out;
        for (const char* layer : {"a", "b", "c", "d"}) {
            out.push_back(value(std::string("shader/") + layer + "/opacity"));
        }
        out.push_back(value("shader/a/twist"));
        out.push_back(value("palette/select"));
        for (std::size_t c = 0; c < 3; ++c) {
            out.push_back(value("sdf/room/material/baseColor", c));
        }
        return out;
    }
    app::LookPickerStatus status() { return engine.lookPickers().status().at(0); }
    json look() { return engine.lookPickers().spec("main")->lookToJson(status().look); }
};

void same(const std::vector<float>& a, const std::vector<float>& b) {
    REQUIRE(a.size() == b.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        INFO("value " << i);
        CHECK(a[i] == Approx(b[i]).margin(1e-4));
    }
}

} // namespace

TEST_CASE("a song's looks: a scrub and another frame rate show what the play shows", "[looks][seek][adr3392]") {
    const fs::path project = write(folder("song"), projectJson(), true);
    Rig played(project);
    std::map<int, std::vector<float>> at; // by tenths of a second
    std::map<int, json> looks;
    std::set<std::string> different;
    bool fading = false;
    for (int tenth = 0; tenth <= 200; tenth += 1) {
        played.play(tenth / 10.0, 60.0);
        at[tenth] = played.shown();
        looks[tenth] = played.look();
        different.insert(looks[tenth].dump());
        fading = fading || (at[tenth][1] > 0.1f && at[tenth][1] < 0.9f);
    }
    CHECK(different.size() >= 8);
    CHECK(fading);
    CHECK(played.status().refused > 0); // some drawn looks were recent ones, and were thrown away

    Rig slower(project);
    for (int tenth = 0; tenth <= 200; tenth += 2) {
        slower.play(tenth / 10.0, 30.0);
        INFO("second " << tenth / 10.0);
        CHECK(slower.look() == looks[tenth]);
        const auto now = slower.shown();
        for (std::size_t i = 0; i < 6; ++i) { // the palette's own blend starts on a frame, so its colours may be one apart
            CHECK(now[i] == Approx(at[tenth][i]).margin(1e-4));
        }
    }
    Rig scrubbed(project);
    for (const int tenth : {137, 21, 200, 55, 56, 3, 90, 0}) {
        scrubbed.seek(tenth / 10.0);
        INFO("scrubbed to " << tenth / 10.0);
        CHECK(scrubbed.look() == looks[tenth]);
        same(scrubbed.shown(), at[tenth]);
    }
    Rig later(project); // a render that starts in the middle
    later.seek(9.0);
    later.at = 9.0;
    later.play(14.0, 60.0);
    same(later.shown(), at[140]);
}

TEST_CASE("the timeline brings looks, holds them and goes to a favourite", "[looks][seek][adr3392]") {
    json pickers = pickerBlock();
    pickers[0]["triggers"] = json::array();
    pickers[0]["minHold"] = 0.0;
    pickers[0]["every"] = 2.0;
    json doc = projectJson(pickers);
    const auto step = [](double t, double v) { return json{{"time", t}, {"value", {v}}, {"interp", "step"}}; };
    doc["timeline"] = {{"enabled", true},
                       {"tracks",
                        {{{"target", "picker/main/hold"}, {"keys", {step(0.0, 1.0), step(6.0, 0.0)}}},
                         {{"target", "picker/main/next"}, {"keys", {step(0.0, 0.0), step(3.0, 1.0), step(3.5, 0.0)}}},
                         {{"target", "picker/main/favourite"}, {"keys", {step(0.0, 0.0), step(5.0, 1.0)}}}}}};
    const fs::path project = write(folder("timeline"), doc, false);
    Rig rig(project);
    rig.play(2.9, 60.0);
    const json first = rig.look();
    CHECK(first == json{{"world", "a"}, {"colour", "red"}, {"twist", 0.5}}); // held
    rig.play(4.9, 60.0);
    const json second = rig.look();
    CHECK(second != first);
    rig.play(5.5, 60.0);
    CHECK(rig.look().at("world") == "d");
    CHECK(rig.look().at("colour") == "blue");
    const auto mid = rig.shown();
    rig.play(7.5, 60.0);
    const json timed = rig.look(); // let go at 6, and the timer had long run out
    CHECK(timed.at("world").get<std::string>() + timed.at("colour").get<std::string>() != "dblue");

    rig.seek(5.5);
    same(rig.shown(), mid);
    rig.seek(4.0);
    CHECK(rig.look() == second);
    rig.seek(7.5);
    CHECK(rig.look() == timed);
}

TEST_CASE("a person takes the picker over until the playhead moves", "[looks][adr3392]") {
    const fs::path project = write(folder("hands"), projectJson(), true);
    Rig rig(project);
    rig.play(5.0, 60.0);
    const json song = rig.look();
    const std::string saved = rig.engine.projectDocument(project).dump();
    const auto revision = rig.engine.revisions();
    REQUIRE(rig.engine.lookPickers().next("main"));
    rig.play(5.1, 60.0);
    const json theirs = rig.look();
    CHECK(theirs != song);
    CHECK_FALSE(rig.status().song);
    // The same through the parameter, which is what a pad reaches.
    rig.engine.params().find("picker/main/next")->setBaseComponent(0, 1.0f);
    rig.play(5.2, 60.0);
    CHECK(rig.look() != theirs);
    rig.play(5.3, 60.0);
    const json still = rig.look();
    rig.engine.params().find("picker/main/next")->setBaseComponent(0, 0.0f);
    rig.play(5.4, 60.0);
    CHECK(rig.look() == still);
    // What a performer does is not the project's.
    CHECK(rig.engine.projectDocument(project).dump() == saved);
    CHECK(rig.engine.revisions() == revision);
    rig.seek(5.0);
    CHECK(rig.look() == song);
    CHECK(rig.status().song);

    // Hold, and a lock, last through a seek.
    REQUIRE(rig.engine.lookPickers().setHold("main", true));
    rig.play(12.0, 60.0);
    CHECK(rig.look() == song);
    rig.seek(14.0);
    CHECK(rig.look() == song);
    REQUIRE(rig.engine.lookPickers().setHold("main", false));
    REQUIRE(rig.engine.lookPickers().setLocked("main", "world", true));
    std::set<std::string> colours;
    for (double t = 14.0; t < 22.0; t += 0.1) {
        rig.play(t, 60.0);
        CHECK(rig.look().at("world") == song.at("world"));
        colours.insert(rig.look().at("colour").get<std::string>());
    }
    CHECK(colours.size() > 1);
    CHECK_FALSE(rig.engine.lookPickers().setLocked("main", "nothing", true));
    CHECK_FALSE(rig.engine.lookPickers().next("nobody"));
}

TEST_CASE("with a live input the looks go on from the ones of earlier shows, and the project is left alone", "[looks][adr3392]") {
    const fs::path dir = folder("live");
    json pickers = pickerBlock();
    pickers[0]["triggers"] = json::array();
    pickers[0]["slots"].erase(2);
    pickers[0]["slots"].erase(1); // four looks in all
    pickers[0]["start"] = {{"world", "a"}};
    pickers[0]["favourites"] = json::array();
    pickers[0]["slots"][0]["options"] = json::array({{{"layer", "a"}}, {{"layer", "b"}}, {{"layer", "c"}}, {{"layer", "d"}}});
    pickers[0].erase("energy");
    pickers[0]["noRepeat"] = 3;
    json doc = projectJson(pickers);
    doc["sonic"] = {{"live", true}};
    const fs::path project = write(dir, doc, false);
    auto store = std::make_shared<app::LookMemoryStore>(dir / "memory");
    std::vector<std::string> shown;
    const auto show = [&](int looks) {
        app::Engine engine(app::EngineMode::Live);
        engine.setLookMemoryStore(std::make_shared<app::LookMemoryStore>(dir / "memory"));
        REQUIRE(engine.loadProject(project).has_value());
        double t = 0.0;
        const auto frame = [&] {
            t += 1.0 / 60.0;
            engine.update(FrameTime{t, 1.0 / 60.0, static_cast<std::uint64_t>(t * 60.0)});
        };
        frame();
        CHECK_FALSE(engine.lookPickers().status().at(0).song);
        const std::string saved = engine.projectDocument(project).dump();
        for (int i = 0; i < looks; ++i) {
            REQUIRE(engine.lookPickers().next("main"));
            frame();
            const auto now = engine.lookPickers().spec("main")->lookToJson(engine.lookPickers().status().at(0).look);
            shown.push_back(now.at("world").get<std::string>());
        }
        CHECK(engine.projectDocument(project).dump() == saved);
        auto writer = std::make_shared<app::LookMemoryStore>(dir / "memory");
        engine.setLookMemoryStore(writer);
        CHECK_FALSE(writer->unwritten());
        engine.keepLookMemory();
        CHECK(writer->unwritten());
        REQUIRE(writer->write().has_value());
        CHECK_FALSE(writer->unwritten());
    };
    show(2);
    show(1); // begins at a again, as the project says
    // a, x, y | a, z: the one not shown yet, which a picker with no memory would find one time in three
    CHECK(std::set<std::string>(shown.begin(), shown.end()).size() == 3);
    CHECK_FALSE(std::set<std::string>(shown.begin(), shown.end()).contains("a"));
    CHECK(fs::exists(store->fileFor(project)));
    CHECK(store->get(project).at("main").at("picks") == 3); // the start is not a pick
}

TEST_CASE("the block: saved, put back, refused, and kept when it cannot be read", "[looks][adr3392]") {
    const fs::path dir = folder("block");
    const fs::path project = write(dir, projectJson(), false);
    Rig rig(project);
    rig.play(0.5, 60.0);
    const json block = rig.engine.projectBlock("lookPickers");
    REQUIRE(block.size() == 1);
    REQUIRE(rig.engine.saveProject(dir / "again.json").has_value());
    CHECK(json::parse(std::ifstream(dir / "again.json")).at("lookPickers") == block);
    CHECK_FALSE(json::parse(std::ifstream(dir / "again.json")).value("parameters", json::object()).dump().find("picker/") != std::string::npos);

    json changed = block;
    changed[0]["transition"] = 3.0;
    REQUIRE(rig.engine.lookPickers().setHold("main", true));
    REQUIRE(rig.engine.applyProjectBlocks({{"lookPickers", changed}}).has_value());
    CHECK(rig.engine.params().find("picker/main/transition")->baseComponent(0) == 3.0f);
    CHECK(rig.status().hold); // the performer's hand stays
    REQUIRE(rig.engine.applyProjectBlocks({{"lookPickers", json()}}).has_value());
    CHECK(rig.engine.params().find("picker/main/hold") == nullptr);
    rig.play(0.6, 60.0);
    CHECK(rig.value("shader/b/opacity") == 1.0f); // nobody holds it down any more
    REQUIRE(rig.engine.applyProjectBlocks({{"lookPickers", block}}).has_value());
    CHECK(rig.engine.projectBlock("lookPickers") == block);

    json bad = block;
    bad[0]["slots"][0]["kind"] = "layer";
    CHECK_FALSE(rig.engine.applyProjectBlocks({{"lookPickers", bad}}).has_value());
    CHECK(rig.engine.projectBlock("lookPickers") == block);
    Rig broken(write(dir, projectJson(bad), false, "bad.json"));
    CHECK(broken.engine.lookPickers().empty());
    CHECK(broken.engine.projectDocument(dir / "bad.json").at("lookPickers") == bad);

    // Another project's pickers do not stay, nor their hold.
    REQUIRE(rig.engine.loadProject(project).has_value());
    CHECK_FALSE(rig.status().hold);
    rig.engine.newProject();
    CHECK(rig.engine.lookPickers().empty());
    CHECK(rig.engine.params().find("picker/main/hold") == nullptr);
}

TEST_CASE("a take plays the looks that were seen", "[looks][take][adr3392]") {
    const fs::path dir = folder("take");
    json doc = projectJson();
    doc["sonic"] = {{"live", true}};
    const fs::path project = write(dir, doc, false);
    std::uint64_t host = 1'000'000'000ull;
    std::vector<std::pair<double, json>> seen;
    fs::path take;
    {
        app::Engine engine(app::EngineMode::Live);
        engine.setLookMemoryStore(std::make_shared<app::LookMemoryStore>(dir / "memory"));
        REQUIRE(engine.loadProject(project).has_value());
        double t = 0.0;
        const auto look = [&] { return engine.lookPickers().spec("main")->lookToJson(engine.lookPickers().status().at(0).look); };
        const auto frame = [&] {
            t += 1.0 / 60.0;
            host += 16'666'667ull;
            engine.update(FrameTime{t, 1.0 / 60.0, static_cast<std::uint64_t>(t * 60.0)});
        };
        for (int i = 0; i < 5; ++i) { // a picker with a past
            REQUIRE(engine.lookPickers().next("main"));
            frame();
        }
        app::TakeRecorderOptions o;
        o.name = "looks";
        o.now = [&] { return host; };
        o.startThread = false;
        auto recorder = app::TakeRecorder::start(engine, o);
        INFO((recorder ? std::string() : recorder.error().message));
        REQUIRE(recorder.has_value());
        const double from = t;
        seen.emplace_back(0.0, look());
        for (int f = 0; f < 240; ++f) {
            if (f % 60 == 30) {
                REQUIRE(engine.lookPickers().next("main"));
            }
            frame();
            (*recorder)->frame();
            if (look() != seen.back().second) {
                seen.emplace_back(t - from, look());
            }
        }
        REQUIRE((*recorder)->stop().has_value());
        take = dir / "takes" / "looks";
    }
    REQUIRE(seen.size() >= 4);
    const auto playback = [&](const fs::path& from) {
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadProject(project).has_value());
        app::TakePlayerOptions o;
        o.rate = {60, 1};
        auto player = app::TakePlayer::open(engine, from, o);
        INFO((player ? std::string() : player.error().message));
        REQUIRE(player.has_value());
        std::vector<json> looks;
        for (std::uint64_t f = 0; f < 235; ++f) {
            REQUIRE((*player)->seek(f).has_value());
            looks.push_back(engine.lookPickers().spec("main")->lookToJson(engine.lookPickers().status().at(0).look));
        }
        // Back to the middle: the same one.
        REQUIRE((*player)->seek(100).has_value());
        CHECK(engine.lookPickers().spec("main")->lookToJson(engine.lookPickers().status().at(0).look) == looks[100]);
        return looks;
    };
    const auto looks = playback(take);
    for (std::size_t i = 0; i < seen.size(); ++i) {
        const auto frame = static_cast<std::size_t>(seen[i].first * 60.0) + 3;
        INFO("look " << i << " at frame " << frame);
        REQUIRE(frame < looks.size());
        CHECK(looks[frame].at("world") == seen[i].second.at("world"));
        CHECK(looks[frame].at("colour") == seen[i].second.at("colour"));
        CHECK(looks[frame].at("twist").get<float>() == Approx(seen[i].second.at("twist").get<float>()));
    }
    // A take from before the looks were kept: they are chosen again, the same way each time.
    const fs::path old = dir / "takes" / "old";
    fs::copy(take, old, fs::copy_options::recursive);
    json header = json::parse(std::ifstream(old / "take.json"));
    header["setup"].erase("looks");
    std::ofstream(old / "take.json") << header.dump(1);
    CHECK(playback(old) == playback(old));
}

TEST_CASE("a take plays the looks that a pad, the bars, a timer and a person's hands brought", "[looks][take][adr3392]") {
    const fs::path dir = folder("take_hands");
    // One picker for each thing that brings a look, each with a parameter of its own.
    const auto picker = [](const char* name, const char* layer, json more) {
        json options = json::array();
        for (int i = 0; i < 8; ++i) {
            options.push_back({{"name", "o" + std::to_string(i)}, {"value", i / 8.0}});
        }
        json p{{"name", name}, {"minHold", 0.0}, {"transition", 0.5}, {"noRepeat", 6},
               {"slots", {{{"name", "twist"}, {"kind", "values"}, {"blend", true}, {"parameter", std::string("shader/") + layer + "/twist"}, {"options", options}}}}};
        p.update(more);
        return p;
    };
    json doc = projectJson(json::array({picker("pad", "a", {{"triggers", {{{"signal", "control.pad"}}}}}), picker("bars", "b", {{"everyBars", 1}}),
                                        picker("timer", "c", {{"every", 1.7}}), picker("hand", "d", json::object())}));
    doc["sonic"] = {{"live", true}};
    const fs::path project = write(dir, doc, false);
    const std::array<const char*, 4> names{"pad", "bars", "timer", "hand"};
    const auto values = [](app::Engine& engine) {
        std::array<float, 4> out{};
        const std::array<const char*, 4> layers{"a", "b", "c", "d"};
        for (std::size_t i = 0; i < 4; ++i) {
            out[i] = engine.params().find(std::string("shader/") + layers[i] + "/twist")->finalComponent(0);
        }
        return out;
    };
    constexpr int kFrames = 480;
    std::vector<std::array<float, 4>> live;
    std::array<int, 4> changes{};
    std::uint64_t host = 1'000'000'000ull;
    {
        app::Engine engine(app::EngineMode::Live);
        engine.setLookMemoryStore(std::make_shared<app::LookMemoryStore>(dir / "memory"));
        REQUIRE(engine.loadProject(project).has_value());
        const auto map = [&](std::uint8_t note, const char* parameter, const char* signal) {
            control::MidiBinding b;
            b.scope = control::MidiScope::Project;
            b.kind = control::MidiBindKind::Note;
            b.number = note;
            b.velocity = false;
            b.id = "looks-" + std::to_string(note);
            b.target.parameter = parameter;
            b.target.signal = signal;
            b.target.min = 0.0f;
            b.target.max = 1.0f;
            engine.control().map().midi.push_back(b);
        };
        map(60, "", "pad");
        map(61, "picker/hand/next", "");
        engine.control().mappingsChanged();
        const auto key = [&](std::uint8_t note, bool down) {
            engine.control().injectMidi(std::array<std::uint8_t, 3>{static_cast<std::uint8_t>(down ? 0x90 : 0x80), note, 100});
        };
        double t = 0.0;
        const auto frame = [&] {
            t += 1.0 / 60.0;
            host += 16'666'667ull;
            engine.update(FrameTime{t, 1.0 / 60.0, static_cast<std::uint64_t>(t * 60.0)});
        };
        frame();
        for (int tap = 0; tap < 5; ++tap) { // 120 to the minute
            engine.tapTempoAt(tap * 0.5);
        }
        for (int f = 0; f < 200; ++f) { // a past, that no playback knows of
            if (f % 40 == 0) {
                key(60, true);
                key(61, true);
            } else if (f % 40 == 10) {
                key(60, false);
                key(61, false);
            }
            frame();
        }
        key(61, true); // and a look is still coming in when Record is pressed
        for (int f = 0; f < 12; ++f) {
            frame();
        }
        app::TakeRecorderOptions o;
        o.name = "hands";
        o.now = [&] { return host; };
        o.startThread = false;
        auto recorder = app::TakeRecorder::start(engine, o);
        INFO((recorder ? std::string() : recorder.error().message));
        REQUIRE(recorder.has_value());
        std::array<std::uint64_t, 4> serials{};
        for (std::size_t i = 0; i < 4; ++i) {
            serials[i] = engine.lookPickers().status().at(i).serial;
        }
        live.push_back(values(engine));
        for (int f = 0; f < kFrames; ++f) {
            if (f % 90 == 20) {
                key(60, true);
                key(61, true);
            } else if (f % 90 == 40) {
                key(60, false);
                key(61, false);
            }
            if (f == 200) {
                REQUIRE(engine.lookPickers().setHold("timer", true));
                REQUIRE(engine.lookPickers().setLocked("bars", "twist", true));
            } else if (f == 330) {
                REQUIRE(engine.lookPickers().setHold("timer", false));
                REQUIRE(engine.lookPickers().setLocked("bars", "twist", false));
            } else if (f == 400) {
                REQUIRE(engine.lookPickers().next("hand"));
            }
            frame();
            live.push_back(values(engine));
            for (std::size_t i = 0; i < 4; ++i) {
                if (const auto now = engine.lookPickers().status().at(i).serial; now != serials[i]) {
                    serials[i] = now;
                    ++changes[i];
                }
            }
        }
        REQUIRE((*recorder)->stop().has_value());
    }
    for (std::size_t i = 0; i < 4; ++i) {
        INFO(names[i] << " changed " << changes[i] << " times");
        CHECK(changes[i] >= 2);
    }
    for (const std::uint32_t rate : {60u, 30u}) {
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadProject(project).has_value());
        app::TakePlayerOptions o;
        o.rate = {rate, 1};
        auto player = app::TakePlayer::open(engine, dir / "takes" / "hands", o);
        INFO((player ? std::string() : player.error().message));
        REQUIRE(player.has_value());
        const int step = static_cast<int>(60u / rate);
        std::array<float, 4> worst{};
        std::array<int, 4> where{};
        for (int f = 0; f + 6 < kFrames; f += step) {
            REQUIRE((*player)->seek(static_cast<std::uint64_t>(f / step)).has_value());
            const auto now = values(engine);
            for (std::size_t i = 0; i < 4; ++i) { // the same value within three frames of the night
                float nearest = 1.0f;
                for (int d = -3; d <= 3; ++d) {
                    const auto& was = live[static_cast<std::size_t>(std::clamp(f + d, 0, kFrames))];
                    nearest = std::min(nearest, std::abs(was[i] - now[i]));
                }
                if (nearest > worst[i]) {
                    worst[i] = nearest;
                    where[i] = f;
                }
            }
        }
        for (std::size_t i = 0; i < 4; ++i) {
            INFO(rate << " a second, " << names[i] << ": furthest from the night at frame " << where[i]);
            CHECK(worst[i] < 0.04f);
        }
        REQUIRE((*player)->seek(0).has_value()); // back at its start, the look that was coming in comes in again
        const auto again = values(engine);
        for (std::size_t i = 0; i < 4; ++i) {
            CHECK(std::abs(again[i] - live[0][i]) < 0.04f);
        }
        // A fade written for other slots is left out.
        CHECK_FALSE(engine.lookPickers().resumeRecorded("hand", {{"since", 0.1}, {"transition", 0.5}, {"from", {{"gone", {0.5}}}}}));
        CHECK_FALSE(engine.lookPickers().resumeRecorded("hand", {{"since", 0.1}, {"transition", 0.5}, {"from", {{"twist", {0.5, 1.0}}}}}));
    }
}
