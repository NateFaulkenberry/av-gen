// ADR-3360: a rehearsal plays made-up notes into a private copy of a project and says what each one did. No device is
// opened and nothing is drawn: this is the comparison the job makes before its two pictures.

#include "api/session.hpp"
#include "app/engine.hpp"
#include "app/offline_engine.hpp"
#include "core/time.hpp"
#include "app/rehearsal.hpp"
#include "assets/image.hpp"
#include "audio/audio_file.hpp"
#include "control/control_map.hpp"
#include "signals/source.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

// What these tests say is free, on any machine: a rehearsal refuses under `kRehearsalMemoryBytes`, and a hosted
// runner has less than that.
constexpr std::uint64_t kPlentyFree = 16ull << 30;

struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Live};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;

    Rig() {
        static int serial = 0;
        app::setRehearsalAvailableMemoryForTest(kPlentyFree);
        root = fs::weakly_canonical(testsupport::processTempDir()) / fmt::format("rehearsal_{}", ++serial);
        fs::remove_all(root);
        fs::create_directories(root);
        engine.setLiveControl(false);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::StudioAgent, "test", "1"};
        o.permissions.readRoots = {root};
        o.permissions.writeRoots = {root};
        o.policy = api::HostPolicy::Authoring;
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        ok("project.create", {{"path", "piece/"}, {"scene", "empty"}});
        ok("project.set_live_mode", {{"live", true}});
    }
    ~Rig() {
        app::setRehearsalAvailableMemoryForTest(0);
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    json ok(const std::string& tool, const json& args = json::object()) {
        const auto r = s->call(tool, args);
        INFO(tool << " " << args.dump() << ": " << (r.error ? r.error->message : std::string("ok")));
        REQUIRE(r.success);
        return r.result;
    }
    // Macro knobs, each on its own key from `from`.
    void keys(const json& names, int from) {
        json knobs = json::array();
        for (const auto& n : names) {
            knobs.push_back({{"name", n}, {"default", 0.0}});
        }
        ok("signal.create_source", {{"kind", "macro"}, {"name", "k"}, {"settings", {{"knobs", knobs}}}});
        for (std::size_t i = 0; i < names.size(); ++i) {
            ok("midi.add_mapping", {{"kind", "note"},
                                    {"number", from + static_cast<int>(i)},
                                    {"parameter", "macros/" + names[i].get<std::string>()},
                                    {"curve", "logarithmic"}});
        }
    }
    // A calculated source, which a project file holds and no tool makes.
    void source(const std::string& kind, const std::string& name, const json& settings) {
        auto made = signals::SourceRack::create(kind, name);
        REQUIRE(made != nullptr);
        REQUIRE(made->settingsFromJson(settings).has_value());
        engine.sources().add(std::move(made));
    }
    void route(const std::string& source, const std::string& target, const json& chain = json::object()) {
        json r{{"source", source}, {"target", target}, {"amount", 4.0}};
        if (!chain.empty()) {
            r["chain"] = chain;
        }
        ok("modulation.create", r);
    }
    fs::path snapshot() {
        const fs::path at = root / "snapshot.json";
        REQUIRE(engine.writeProjectCopy(at).has_value());
        return at;
    }
    json rehearse(const json& request) {
        const auto r = app::analyseRehearsal(snapshot(), request, nullptr);
        INFO((r ? std::string("ok") : r.error().message));
        REQUIRE(r.has_value());
        return r->report;
    }
};

const char* const kFocal = "camera/lens/focalLength";
const char* const kFov = "camera/fov";
const char* const kHaze = "scene/volumeEmission";

std::string bytes(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

json sweep() { return {{"sweep", {{"velocity", 64}, {"length", 0.15}}}}; }

// Every file under `root` with what it holds: a rehearsal adds, removes and rewrites none.
std::map<std::string, std::string> contents(const fs::path& root) {
    std::map<std::string, std::string> out;
    for (const auto& e : fs::recursive_directory_iterator(root)) {
        if (e.is_regular_file()) {
            out[fs::relative(e.path(), root).generic_string()] = bytes(e.path());
        }
    }
    return out;
}

} // namespace

TEST_CASE("a sweep names exactly the dead key, the weak key and leaves the good one", "[rehearsal]") {
    Rig rig;
    rig.keys({"good", "weak", "dead"}, 60);
    rig.route("macro.good", kFocal);
    rig.route("macro.weak", kHaze, {{"attackMs", 500.0}});
    const json report = rig.rehearse(sweep());
    INFO(report.dump(2));
    const json& keys = report.at("keys");
    CHECK(keys.at("tested") == 3);
    CHECK(keys.at("dead").at("notes") == json::array({62}));
    REQUIRE(keys.at("weak").at("count") == 1);
    CHECK(keys.at("weak").at("worst").at(0).at("note") == 61);
    // 150 ms into a 500 ms attack: far from full, which is what a knob set to its peak never shows.
    CHECK(keys.at("weak").at("worst").at(0).at("percent").get<int>() < 30);
}

TEST_CASE("a phrase reports each note's strength and first response, and the same twice", "[rehearsal]") {
    Rig rig;
    rig.keys({"a"}, 60);
    rig.route("macro.a", kFocal);
    const json request{{"notes", json::array({{{"note", 60}}, {{"note", 60}, {"velocity", 127}}, {{"note", 70}}})}};
    const json report = rig.rehearse(request);
    INFO(report.dump(2));
    const json& rows = report.at("notes").at("rows");
    CHECK(rows.at(0).at("firstResponseMs").get<int>() <= 17); // one frame: a knob is read on the next, as live
    CHECK(rows.at(0).at("percent") == 75); // velocity 64 through the logarithmic curve
    CHECK(rows.at(1).at("percent") == 100);
    CHECK(rows.at(2).at("changed") == "nothing changed");
    CHECK(report.contains("strongestAt"));
    CHECK(report == rig.rehearse(request));
}

TEST_CASE("a second key on a shared knob that changes nothing is named, and a hit per note cures it", "[rehearsal]") {
    Rig rig;
    rig.ok("signal.create_source",
           {{"kind", "macro"}, {"name", "k"}, {"settings", {{"knobs", json::array({{{"name", "a"}, {"default", 0.0}}})}}}});
    rig.ok("midi.add_mapping", {{"kind", "note"}, {"number", 60}, {"numberHigh", 61}, {"parameter", "macros/a"}});
    rig.route("macro.a", kFocal);
    json report = rig.rehearse(sweep());
    INFO(report.dump(2));
    CHECK(report.at("keys").at("silentSecondKey").at("pairs") == json::array({json::array({60, 61})}));
    CHECK(report.at("keys").at("sameAsNeighbour").at("count") == 1);

    rig.ok("midi.set_channel", {{"name", "hit"}});
    rig.ok("midi.add_mapping", {{"kind", "noteEvent"}, {"number", 60}, {"numberHigh", 61}, {"control", "hit"}});
    rig.route("control.hit", kHaze, {{"decayMs", 300.0}});
    report = rig.rehearse(sweep());
    INFO(report.dump(2));
    CHECK(report.at("keys").at("silentSecondKey").at("count") == 0);
}

TEST_CASE("what moves by itself is not counted as a reaction", "[rehearsal]") {
    Rig rig;
    rig.keys({"a", "quiet"}, 60);
    rig.route("macro.a", kFocal);
    rig.ok("signal.create_source", {{"kind", "lfo"}, {"name", "wobble"}});
    rig.route("lfo.wobble", kFov);
    rig.route("macro.quiet", kFov);
    const json report = rig.rehearse({{"notes", json::array({{{"note", 60}}})}});
    INFO(report.dump(2));
    CHECK(report.at("neverMoved").at("targets") == json::array({kFov}));
}

TEST_CASE("a rehearsal takes unsaved edits and leaves the session and its files alone", "[rehearsal]") {
    Rig rig;
    rig.keys({"a"}, 60);
    rig.ok("project.save");
    rig.route("macro.a", kFocal); // not saved
    const fs::path at = rig.snapshot();
    const auto before = contents(rig.root);
    const auto revision = rig.engine.revisions().project;
    const float base = rig.engine.params().find("macros/a")->baseComponent(0);
    const auto made = app::analyseRehearsal(at, sweep(), nullptr);
    REQUIRE(made.has_value());
    const json& report = made->report;
    CHECK(report.at("keys").at("dead").at("count") == 0);
    CHECK(rig.engine.revisions().project == revision);
    CHECK(rig.engine.params().find("macros/a")->baseComponent(0) == base);
    CHECK(rig.engine.takeRun() == nullptr);
    CHECK(contents(rig.root) == before);
}

TEST_CASE("a rehearsal refuses when memory is short and stops when told", "[rehearsal]") {
    Rig rig;
    rig.keys({"a"}, 60);
    const fs::path at = rig.snapshot();
    app::setRehearsalAvailableMemoryForTest(1ull << 30);
    const auto shortOfMemory = app::analyseRehearsal(at, sweep(), nullptr);
    app::setRehearsalAvailableMemoryForTest(kPlentyFree);
    REQUIRE_FALSE(shortOfMemory.has_value());
    CHECK(shortOfMemory.error().message.find("not enough free memory") != std::string::npos);
    std::atomic<bool> stop{true};
    const auto stopped = app::analyseRehearsal(at, sweep(), &stop);
    REQUIRE_FALSE(stopped.has_value());
    CHECK(stopped.error().message.find("stopped") != std::string::npos);
}

TEST_CASE("a control is judged by what it moves through other signals; one that reaches nothing is still dead", "[rehearsal][reach]") {
    Rig rig;
    int key = 60;
    std::map<std::string, int> on;
    const auto pad = [&](const std::string& name) {
        rig.ok("midi.set_channel", {{"name", name}});
        rig.ok("midi.add_mapping", {{"kind", "note"}, {"number", key}, {"control", name}});
        on[name] = key++;
    };
    const auto signal = [&](const std::string& name, const json& inputs) {
        rig.source("signal", name, {{"combine", "sum"}, {"inputs", inputs}});
    };
    const auto gated = [&](const std::string& source, const std::string& depth, const std::string& target) {
        rig.ok("modulation.create", {{"source", source}, {"target", target}, {"amount", 4.0}, {"depthSource", depth}});
    };
    for (const char* name : {"calculated", "gate", "mapping", "viaMacro", "loop", "setting", "blocked", "unread", "alone"}) {
        pad(name);
    }
    rig.ok("signal.create_source", {{"kind", "lfo"}, {"name", "wobble"}});
    // A calculated signal.
    signal("made", json::array({{{"source", "control.calculated"}}}));
    rig.route("signal.made", kFocal);
    // A route's depth, straight and through an interpret mapping.
    gated("lfo.wobble", "control.gate", kHaze);
    rig.source("interpret", "view",
               {{"mappings", json::array({{{"name", "open"}, {"inputs", json::array({{{"signal", "control.mapping"}}})}}})}});
    gated("lfo.wobble", "visual.open", kFov);
    // A macro that a route moves, read by a calculated signal.
    rig.ok("signal.create_source",
           {{"kind", "macro"}, {"name", "k"}, {"settings", {{"knobs", json::array({{{"name", "m"}, {"default", 0.0}}})}}}});
    rig.route("control.viaMacro", "macros/m");
    signal("fromMacro", json::array({{{"source", "macro.m"}}}));
    rig.route("signal.fromMacro", kHaze);
    // Two signals that read each other.
    signal("there", json::array({{{"source", "control.loop"}}, {{"source", "signal.back"}, {"amount", 0.5}}}));
    signal("back", json::array({{{"source", "signal.there"}, {"amount", 0.5}}}));
    rig.route("signal.back", kFocal);
    // A source's own setting.
    rig.ok("signal.create_source", {{"kind", "lfo"}, {"name", "other"}});
    rig.route("control.setting", "sources/other/rate");
    rig.route("lfo.other", kFov);
    // A gate on something that is not there: connected, and nothing to see.
    rig.ok("midi.set_channel", {{"name", "never"}});
    gated("control.never", "control.blocked", kHaze);
    // A signal nobody reads, and no reader at all.
    signal("unused", json::array({{{"source", "control.unread"}}}));

    const json report = rig.rehearse(sweep());
    INFO(report.dump(2));
    const json& keys = report.at("keys");
    CHECK(keys.at("dead").at("notes") == json::array({on["unread"], on["alone"]}));
    CHECK(keys.at("notJudged").at("notes") == json::array({on["blocked"]}));
    CHECK(keys.at("weak").at("count") == 0);
    CHECK(keys.at("sameAsNeighbour").at("count") == 0);
    bool said = false;
    for (const json& line : report.at("notJudged")) {
        said = said || line.get<std::string>().starts_with(fmt::format("key {}:", on["blocked"]));
    }
    CHECK(said);
}

TEST_CASE("ordinary playing follows knobs through gates, and an unconnected knob is still named", "[rehearsal][reach]") {
    Rig rig;
    const auto knob = [&](const std::string& name, int number) {
        rig.ok("midi.set_channel", {{"name", name}});
        rig.ok("midi.add_mapping", {{"kind", "cc"}, {"number", number}, {"control", name}});
    };
    knob("amount", 1);
    knob("unconnected", 2);
    knob("shut", 3);
    rig.ok("signal.create_source", {{"kind", "lfo"}, {"name", "wobble"}});
    rig.ok("modulation.create", {{"source", "lfo.wobble"}, {"target", kFov}, {"amount", 4.0}, {"depthSource", "control.amount"}});
    rig.ok("midi.set_channel", {{"name", "never"}});
    rig.ok("modulation.create", {{"source", "control.never"}, {"target", kHaze}, {"amount", 4.0}, {"depthSource", "control.shut"}});
    const json report = rig.rehearse({{"phrase", "ordinary"}});
    INFO(report.dump(2));
    const json& knobs = report.at("ordinary").at("knobs");
    CHECK(knobs.at("dead").at("names") == json::array({"cc 2"}));
    CHECK(knobs.at("notJudged") == json::array({"cc 3"}));
}

TEST_CASE("a sweep does not say of a knob's value that nothing moved it", "[rehearsal][reach]") {
    Rig rig;
    rig.keys({"a"}, 60);
    rig.route("macro.a", kFocal);
    rig.ok("midi.set_channel", {{"name", "level"}});
    rig.ok("midi.add_mapping", {{"kind", "cc"}, {"number", 7}, {"control", "level"}});
    rig.route("control.level", kHaze);
    const json report = rig.rehearse(sweep());
    INFO(report.dump(2));
    CHECK(report.at("neverMoved").at("count") == 0);
}

TEST_CASE("the share of a picture that differs", "[rehearsal]") {
    const fs::path dir = fs::weakly_canonical(testsupport::processTempDir());
    std::vector<std::uint8_t> a(16 * 4, 40), b = a;
    b[0] = 200;     // one pixel of 16 plainly
    b[5 * 4] = 44;  // another by too little to see
    REQUIRE(assets::writePng(dir / "a.png", 4, 4, a).has_value());
    REQUIRE(assets::writePng(dir / "b.png", 4, 4, b).has_value());
    const auto share = app::pictureDifference(dir / "a.png", dir / "b.png");
    REQUIRE(share.has_value());
    CHECK(*share == 1.0 / 16.0);
}


TEST_CASE("a phrase plays against sound, and what the sound does is not counted as the keys", "[rehearsal]") {
    Rig rig;
    rig.keys({"a"}, 60);
    rig.route("macro.a", kFocal);
    // A parameter a key writes, that sound and an LFO move as well: the scene is moving while the keys are judged.
    rig.ok("midi.add_mapping", {{"kind", "note"}, {"number", 61}, {"parameter", kHaze}});
    rig.route("response.level", kHaze);
    rig.ok("signal.create_source", {{"kind", "lfo"}, {"name", "wobble"}});
    rig.route("lfo.wobble", kHaze);
    const json report = rig.rehearse({{"notes", json::array({{{"note", 70}}})}, {"details", true}});
    INFO(report.dump(2));
    REQUIRE(report.contains("sound"));
    CHECK(report.at("sound").at("kind") == "synthetic");
    CHECK(report.at("sound").at("movingWithoutKeys").get<int>() >= 1);
    for (const json& r : report.at("details").at("routes")) {
        CHECK(r.at("peak").get<double>() == 0.0);
    }
    CHECK(report == rig.rehearse({{"notes", json::array({{{"note", 70}}})}, {"details", true}}));
}

TEST_CASE("an audio file can be the sound, and a silent one is refused", "[rehearsal]") {
    Rig rig;
    rig.keys({"a"}, 60);
    rig.route("macro.a", kFocal);
    rig.route("response.level", kHaze);
    const auto wav = [&](const char* name, float level) {
        std::vector<float> samples(48000 * 2);
        for (std::size_t i = 0; i < samples.size(); ++i) {
            samples[i] = (i / 200) % 2 == 0 ? level : -level;
        }
        const fs::path at = rig.root / "piece" / name;
        REQUIRE(audio::AudioFile::fromInterleaved(std::move(samples), 2, 48000).writeWav(at).has_value());
        return at.string();
    };
    const fs::path at = rig.snapshot();
    const json notes = json::array({{{"note", 60}}});
    const auto loud = app::analyseRehearsal(at, {{"notes", notes}, {"sound", {{"file", wav("loud.wav", 0.5f)}}}}, nullptr);
    REQUIRE(loud.has_value());
    CHECK(loud->report.at("sound").at("kind") == "file");
    CHECK(loud->report.at("sound").at("movingWithoutKeys").get<int>() >= 1);
    const auto silent =
        app::analyseRehearsal(at, {{"notes", notes}, {"sound", {{"file", wav("silent.wav", 0.0f)}}}}, nullptr);
    REQUIRE_FALSE(silent.has_value());
    CHECK(silent.error().message.find("silent") != std::string::npos);
}

TEST_CASE("ordinary playing names what only answers when hit hard or held", "[rehearsal]") {
    Rig rig;
    rig.ok("signal.create_source",
           {{"kind", "macro"},
            {"name", "k"},
            {"settings",
             {{"knobs", json::array({{{"name", "good"}, {"default", 0.0}},
                                     {{"name", "hard"}, {"default", 0.0}},
                                     {{"name", "slow"}, {"default", 0.0}}})}}}});
    rig.ok("midi.add_mapping",
           {{"kind", "note"}, {"number", 60}, {"parameter", "macros/good"}, {"curve", "logarithmic"}});
    rig.ok("midi.add_mapping", {{"kind", "note"}, {"number", 62}, {"parameter", "macros/hard"}});
    rig.ok("midi.add_mapping", {{"kind", "note"}, {"number", 64}, {"parameter", "macros/slow"}});
    rig.route("macro.good", kFocal);
    rig.route("macro.hard", kHaze);
    rig.route("macro.slow", kFov, {{"attackMs", 1000.0}});
    const json report = rig.rehearse({{"phrase", "ordinary"}});
    INFO(report.dump(2));
    const json& keys = report.at("ordinary").at("keys");
    CHECK(keys.at("tried") == 3);
    CHECK(keys.at("notTried").at("count") == 0);
    CHECK(keys.at("onlyHard") == json::array({62}));
    CHECK(keys.at("onlyHeld") == json::array({64}));
    CHECK(keys.at("nothing") == json::array());
    CHECK(report.at("ordinary").at("chords").at("tried").get<int>() >= 1);
    // A key mapping hears the sustain pedal: the pedal holds its gate.
    CHECK(report.at("ordinary").at("pedal").at("listens") == true);
}

TEST_CASE("ordinary playing says when something hears the sustain pedal", "[rehearsal]") {
    Rig rig;
    // A toggle: a key the pedal does not hold. Its long release is not the pedal either.
    rig.ok("signal.create_source",
           {{"kind", "macro"}, {"name", "k"}, {"settings", {{"knobs", json::array({{{"name", "a"}, {"default", 0.0}}})}}}});
    rig.ok("midi.add_mapping", {{"kind", "note"}, {"number", 60}, {"parameter", "macros/a"}, {"toggle", true}});
    rig.route("macro.a", kFocal, {{"decayMs", 2000.0}});
    json report = rig.rehearse({{"phrase", "ordinary"}});
    INFO(report.dump(2));
    CHECK(report.at("ordinary").at("pedal").at("listens") == false);
    rig.route("notes.held", kHaze); // the notes held, which the pedal keeps held
    report = rig.rehearse({{"phrase", "ordinary"}});
    INFO(report.dump(2));
    CHECK(report.at("ordinary").at("pedal").at("listens") == true);
}

TEST_CASE("ordinary playing works with knobs only and with pads only", "[rehearsal]") {
    {
        Rig rig;
        rig.ok("signal.create_source",
               {{"kind", "macro"}, {"name", "k"}, {"settings", {{"knobs", json::array({{{"name", "a"}, {"default", 0.0}}})}}}});
        rig.ok("midi.add_mapping", {{"kind", "cc"}, {"number", 21}, {"parameter", "macros/a"}});
        rig.route("macro.a", kFocal);
        const json report = rig.rehearse({{"phrase", "ordinary"}});
        INFO(report.dump(2));
        CHECK(report.at("ordinary").at("keys").at("tried") == 0);
        CHECK(report.at("ordinary").at("knobs").at("tried") == 1);
        CHECK(report.at("ordinary").at("knobs").at("dead").at("count") == 0);
    }
    {
        Rig rig;
        rig.ok("midi.set_channel", {{"name", "hit"}});
        rig.ok("midi.add_mapping", {{"kind", "noteEvent"}, {"number", 36}, {"control", "hit"}});
        rig.route("control.hit", kHaze, {{"decayMs", 300.0}});
        const json report = rig.rehearse({{"phrase", "ordinary"}});
        INFO(report.dump(2));
        CHECK(report.at("ordinary").at("keys").at("tried") == 1);
        CHECK(report.at("ordinary").at("keys").at("nothing") == json::array());
        CHECK(report.at("ordinary").at("knobs").at("tried") == 0);
    }
}

// ---- motion: a value that stops dead -----------------------------------------------------------------------------

TEST_CASE("a hard stop is found; an eased stop, a cut and noise are not", "[rehearsal]") {
    const auto series = [](const auto& f) {
        std::vector<float> v;
        for (int i = 0; i < 240; ++i) {
            v.push_back(static_cast<float>(f(static_cast<double>(i))));
        }
        return v;
    };
    const auto hard = app::hardStops(series([](double i) { return std::min(i, 90.0) * 0.01; }));
    REQUIRE(hard.size() == 1);
    CHECK(hard.front() >= 89);
    CHECK(hard.front() <= 92);
    // Eased: a steady rise that slows over a second.
    CHECK(app::hardStops(series([](double i) {
              const double t = std::min(std::max(i - 90.0, 0.0), 60.0);
              return 0.01 * (std::min(i, 90.0) + t - t * t / 120.0);
          })).empty());
    CHECK(app::hardStops(series([](double i) { return 1.0 - std::exp(-i / 40.0); })).empty());
    // A cut: the value jumps and then holds, or jumps and goes on.
    CHECK(app::hardStops(series([](double i) { return i < 90 ? i * 0.01 : 2.0; })).empty());
    CHECK(app::hardStops(series([](double i) { return i < 90 ? i * 0.01 : 0.95; })).empty());
    CHECK(app::hardStops(series([](double i) { return i * 0.01 + (i >= 90 ? 1.0 : 0.0); })).empty());
    // A step from rest, a wave, and something noisy.
    CHECK(app::hardStops(series([](double i) { return i >= 90 ? 1.0 : 0.0; })).empty());
    CHECK(app::hardStops(series([](double i) { return std::sin(i / 20.0); })).empty());
    CHECK(app::hardStops(series([](double i) { return std::fmod(i * i * 0.137, 1.0); })).empty());
}

TEST_CASE("a phrase says when growth hits its limit dead, and when the scene then holds still", "[rehearsal]") {
    Rig rig;
    // A new project's own routes answer sound, which plays on after the keys: take them out, so only this moves.
    while (!rig.engine.modulator().routes().empty()) {
        rig.ok("modulation.remove", {{"index", 0}});
    }
    rig.keys({"grow"}, 60);
    rig.route("macro.grow", kHaze, {{"integrate", true}, {"integrateMax", 2.0}});
    const json request{{"notes", json::array({{{"note", 60}, {"velocity", 127}, {"length", 4.0}}})}};
    json report = rig.rehearse(request);
    INFO(report.dump(2));
    const json& motion = report.at("motion");
    CHECK(motion.at("hardStops").at("count") == 1);
    REQUIRE_FALSE(motion.at("hardStops").at("first").empty());
    CHECK(motion.at("hardStops").at("first").at(0).at("target") == kHaze);
    CHECK(motion.at("holdsStillAfter") == true);
    // Something that keeps idling is not a frozen scene.
    rig.ok("signal.create_source", {{"kind", "lfo"}, {"name", "idle"}});
    rig.route("lfo.idle", kFov);
    report = rig.rehearse(request);
    INFO(report.dump(2));
    CHECK(report.at("motion").at("holdsStillAfter") == false);
}

// ---- the pictures: too bright, flashing, hidden changes, the clip ------------------------------------------------

namespace {

void frame(const fs::path& dir, int index, std::uint8_t level, int bright = 0) {
    std::vector<std::uint8_t> pixels(8 * 8 * 4, level);
    for (int i = 0; i < bright * 4; ++i) {
        pixels[static_cast<std::size_t>(i)] = 255;
    }
    fs::create_directories(dir);
    REQUIRE(assets::writePng(dir / fmt::format("frame_{:06}.png", index), 8, 8, pixels).has_value());
}

} // namespace

TEST_CASE("the pictures say what is near white, what flashes and what cannot be seen", "[rehearsal]") {
    const fs::path root = fs::weakly_canonical(testsupport::processTempDir()) / "concluded";
    fs::remove_all(root);
    const fs::path staging = root / "staging", picture = root / "out" / "strongest.png";
    app::RehearsalPictures pictures;
    for (const char* name : {"strongest", "strongest-without", "all-keys", "all-keys-without"}) {
        pictures.takes.push_back({.name = name});
        frame(app::rehearsalTakeDir(staging, name), 0, 40, std::string(name) == "all-keys" ? 16 : 0);
    }
    // Two keys probed: the second changes nothing anybody can see.
    for (const char* name : {"hidden", "hidden-without"}) {
        pictures.takes.push_back({.name = name, .frames = 2, .fps = 10.0});
    }
    frame(app::rehearsalTakeDir(staging, "hidden"), 0, 40, 8);
    frame(app::rehearsalTakeDir(staging, "hidden"), 1, 40);
    frame(app::rehearsalTakeDir(staging, "hidden-without"), 0, 40);
    frame(app::rehearsalTakeDir(staging, "hidden-without"), 1, 40);
    pictures.probes = {{{60}, 0}, {{62, 63}, 1}};
    pictures.notJudged = {70};
    pictures.takes.push_back({.name = "clip", .frames = 12, .fps = 30.0});
    for (int i = 0; i < 12; ++i) {
        frame(app::rehearsalTakeDir(staging, "clip"), i, i == 6 ? 200 : 40);
    }
    auto running = app::concludePictures({{"judged", 1}}, pictures, staging, picture);
    const app::ConcludedPictures done = running.get();
    INFO(done.report.dump(2));
    CHECK(done.ranOn != std::this_thread::get_id());
    CHECK(done.error.empty());
    const json& r = done.report;
    CHECK(r.at("judged") == 1);
    CHECK(r.at("bright").at("everyKeyHeld").get<double>() == 0.25);
    CHECK(r.at("bright").at("everyKeyHeldWithoutKeys").get<double>() == 0.0);
    CHECK(r.at("flashing").at("largestStep").get<double>() == 160.0);
    CHECK(r.at("flashing").at("steps") == 2); // up and down again
    CHECK(r.at("hidden").at("keys") == json::array({62, 63}));
    CHECK(r.at("hidden").at("judged") == 3);
    CHECK(r.at("hidden").at("notJudged") == json::array({70}));
    CHECK(fs::exists(fs::path(r.at("clip").at("contactSheet").get<std::string>())));
    CHECK(fs::exists(fs::path(r.at("bright").at("everyKeyHeldPicture").get<std::string>())));
    CHECK(fs::exists(root / "out" / "strongest-without.png"));
    CHECK(r.at("pictures").at("differingPixels") == 0.0);
    // A take that drew nothing is said, not passed over.
    fs::remove_all(app::rehearsalTakeDir(staging, "clip"));
    CHECK_FALSE(app::concludePictures(json::object(), pictures, staging, picture).get().error.empty());
}

TEST_CASE("a rehearsal plans its pictures: every key held, one probe per set of targets, and names the rest", "[rehearsal]") {
    Rig rig;
    json names = json::array();
    for (int i = 0; i < 20; ++i) {
        names.push_back(fmt::format("k{}", i));
    }
    rig.ok("signal.create_source", {{"kind", "macro"},
                                    {"name", "k"},
                                    {"settings", {{"knobs", [&] {
                                                       json knobs = json::array();
                                                       for (const auto& n : names) {
                                                           knobs.push_back({{"name", n}, {"default", 0.0}});
                                                       }
                                                       return knobs;
                                                   }()}}}});
    // 18 keys move their own target; two more move what the first does.
    const std::vector<std::string> targets{
        "camera/fov", "camera/lens/focalLength", "scene/volumeEmission", "scene/volumeDensity", "scene/volumeJitter",
        "camera/lens/aperture", "scene/volumeSteps", "scene/volumeMaxDistance"};
    for (int i = 0; i < 20; ++i) {
        rig.ok("midi.add_mapping", {{"kind", "note"}, {"number", 40 + i}, {"parameter", "macros/" + names[i].get<std::string>()}});
        const int set = i >= 18 ? 0 : i;
        rig.route("macro." + names[i].get<std::string>(), targets[static_cast<std::size_t>(set) % 8].c_str());
        if (set >= 8) { // a second target makes the set its own
            rig.route("macro." + names[i].get<std::string>(), targets[static_cast<std::size_t>(set / 8 + set % 7) % 8].c_str());
        }
    }
    const fs::path at = rig.snapshot();
    const auto made = app::analyseRehearsal(at, sweep(), nullptr);
    REQUIRE(made.has_value());
    const app::RehearsalPictures& p = made->pictures;
    std::vector<std::string> takes;
    for (const auto& t : p.takes) {
        takes.push_back(t.name);
    }
    CHECK(takes == std::vector<std::string>{"strongest", "strongest-without", "all-keys", "all-keys-without", "clip",
                                            "hidden", "hidden-without"});
    CHECK(p.probes.size() <= 16);
    CHECK(p.probes.size() >= 8);
    std::set<int> seen(p.notJudged.begin(), p.notJudged.end());
    for (const auto& probe : p.probes) {
        for (const int k : probe.keys) {
            CHECK(seen.insert(k).second);
        }
    }
    CHECK(seen.size() == 20); // every key is judged or named
    CHECK(made->report.at("loudest").at("values").contains("camera/fov"));
}

TEST_CASE("made-up playing arrives in a take drawn at ten frames a second", "[rehearsal]") {
    Rig rig;
    rig.keys({"a"}, 60);
    auto made = app::makeOfflineRenderEngine(rig.snapshot());
    REQUIRE(made.has_value());
    app::Engine& copy = **made;
    app::RehearsalInput::install(copy, std::make_shared<app::RehearsalInput>(
                                           std::vector<app::RehearsalEvent>{{0.5, 0x90, 60, 127}}));
    FixedStepClock clock(10.0);
    for (int f = 0; f < 12; ++f) {
        copy.update(copy.tick(clock));
    }
    CHECK(copy.params().find("macros/a")->finalComponent(0) > 0.5f);
}

TEST_CASE("a rehearsal out of time answers with what it tried and names the rest", "[rehearsal]") {
    Rig rig;
    rig.keys({"a", "b", "c"}, 60);
    rig.route("macro.a", kFocal);
    rig.route("macro.b", kFocal);
    rig.route("macro.c", kFocal);
    json request = sweep();
    const json whole = rig.rehearse(request);
    CHECK(whole.at("keys").at("tested") == 3);
    CHECK_FALSE(whole.contains("partial"));
    request["maxSeconds"] = 0.0001; // nothing but the first key has time
    const json report = rig.rehearse(request);
    INFO(report.dump(2));
    CHECK(report.at("keys").at("tested") == 1);
    CHECK(report.at("keys").at("dead").at("count") == 0); // a key not tried is not dead
    REQUIRE(report.contains("partial"));
    CHECK(report.at("partial").at("notTried").at("notes") == json::array({61, 62}));
}

TEST_CASE("a rehearsal says what it is doing while it loads and plays", "[rehearsal]") {
    Rig rig;
    rig.keys({"a", "b"}, 60);
    rig.route("macro.a", kFocal);
    std::vector<std::pair<double, std::string>> said;
    const auto r = app::analyseRehearsal(rig.snapshot(), sweep(), nullptr,
                                         [&](double at, const std::string& what) { said.emplace_back(at, what); });
    REQUIRE(r.has_value());
    REQUIRE(said.size() >= 3);
    CHECK(std::is_sorted(said.begin(), said.end(), [](const auto& a, const auto& b) { return a.first < b.first; }));
    CHECK(said.front().second.find("loading") != std::string::npos);
    CHECK(std::any_of(said.begin(), said.end(),
                      [](const auto& s) { return s.second.find("playing") != std::string::npos; }));
}

TEST_CASE("pictures there is no time for are left out by name, a pair together", "[rehearsal]") {
    app::RehearsalPictures pictures;
    for (const char* name : {"strongest", "strongest-without", "all-keys", "all-keys-without", "clip", "hidden",
                             "hidden-without"}) {
        app::RehearsalTake take;
        take.name = name;
        pictures.takes.push_back(take);
    }
    pictures.probes.push_back({{60}, 3});
    CHECK(app::leaveOut(pictures, 4) == std::vector<std::string>{"clip", "hidden"});
    CHECK(pictures.takes.size() == 4);
    CHECK(pictures.probes.empty());
}
