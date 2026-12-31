// The live-scene tools (ADR-3320): project.set_live_mode, the midi.* tools, and the route liveness that goes with them.
// No device is opened: MIDI bytes are injected (ControlHub::injectMidi) and the audio input, where a case needs one, is
// the synthetic capture backend standing in for the input the person opens.

#include "ai/agent_roles.hpp"
#include "ai/transaction.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/live_audio_policy.hpp"
#include "audio/synthetic_capture.hpp"
#include "control/control_map.hpp"
#include "control/midi_learn.hpp"
#include "core/time.hpp"
#include "ui/studio/playing_line.hpp"
#include "support/temp_dir.hpp"

#include <future>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>

#include <algorithm>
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
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

// A live engine with no MIDI or OSC opened, a saved empty project, and a session under Studio's undo history.
struct Rig {
    fs::path root;
    app::Engine engine;
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    FixedStepClock clock{60.0};
    bool show = false;

    explicit Rig(app::EngineMode mode = app::EngineMode::Live,
                 api::HostPolicy policy = api::HostPolicy::Authoring,
                 api::ClientKind kind = api::ClientKind::StudioAgent, bool apart = false)
        : engine(mode) {
        static int serial = 0;
        root = fs::weakly_canonical(testsupport::processTempDir()) / fmt::format("live_tools_{}", ++serial);
        fs::remove_all(root);
        fs::create_directories(root);
        engine.setLiveControl(false);
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "test", "1"};
        o.permissions.readRoots = {root};
        o.permissions.writeRoots = {root};
        o.policy = policy;
        o.keepsPlayingApart = apart;
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        ok("project.create", {{"path", "piece/"}, {"scene", "empty"}});
        ok("document.patch", {{"document", "scene"},
                              {"patch", json::array({{{"op", "add"},
                                                      {"path", "/lights"},
                                                      {"value", json::array({{{"name", "sun"}, {"type", "directional"},
                                                                              {"direction", {0.0, -1.0, 0.0}},
                                                                              {"intensity", 2.0}}})}}})}});
        ok("signal.create_source", {{"kind", "macro"},
                                    {"name", "knobs"},
                                    {"settings", {{"knobs", json::array({{{"name", "drive"}}})}}}});
        ok("project.save");
        edits.attach(&engine);
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, s->transactionSink());
        REQUIRE(s->setTransactionSink(sink.get()).has_value());
    }
    ~Rig() {
        static_cast<void>(s->setTransactionSink(nullptr));
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // This thread runs the frames, so a read that needs the copy built off it is told to ask again (ADR-3342).
    api::CallResult call(const std::string& tool, const json& args = json::object()) {
        for (int i = 0;; ++i) {
            api::CallResult r = s->call(tool, args);
            if (i == 6000 || !r.error || r.error->code != ai::ToolErrorCode::Busy ||
                r.error->details.value("field", std::string{}) != "playing") {
                return r;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    json ok(const std::string& tool, const json& args = json::object()) {
        const auto r = call(tool, args);
        INFO(tool << " " << args.dump() << ": " << (r.error ? r.error->message : std::string("ok")));
        REQUIRE(r.success);
        return r.result;
    }
    // The refusal's message, for a call that must fail.
    std::string refused(const std::string& tool, const json& args) {
        const auto r = call(tool, args);
        INFO(tool << " " << args.dump());
        REQUIRE_FALSE(r.success);
        REQUIRE(r.error.has_value());
        return r.error->message;
    }
    void frames(int n = 2) {
        for (int i = 0; i < n; ++i) {
            engine.update(engine.tick(clock));
        }
    }
    void cc(int number, int value, int channel = 0) {
        engine.control().injectMidi(std::array<std::uint8_t, 3>{static_cast<std::uint8_t>(0xB0 | channel),
                                                                static_cast<std::uint8_t>(number),
                                                                static_cast<std::uint8_t>(value)});
        frames();
    }
    float base(const std::string& path) {
        const params::IParameter* p = engine.params().find(path);
        REQUIRE(p != nullptr);
        return p->baseComponent(0);
    }
    float signal(const std::string& name) {
        const auto id = engine.signals().find(name);
        REQUIRE(id.has_value());
        return engine.signals().value(*id);
    }
    fs::path file() const { return root / "piece" / "piece.json"; }
    json saved() {
        ok("project.save");
        std::ifstream in(file());
        return json::parse(in);
    }
    void undo() {
        REQUIRE(edits.history().undo(engine).ok());
        frames();
    }
    void redo() {
        REQUIRE(edits.history().redo(engine).ok());
        frames();
    }
    // A mapping as the person makes one in the MIDI panel (Learn).
    std::string learn(int number, const std::string& parameter) {
        control::MidiBinding b;
        b.scope = control::MidiScope::Project;
        b.number = number;
        b.target.parameter = parameter;
        const std::string id = control::commitMidiLearn(engine.control().map(), engine.midiSceneKey(), b,
                                                        control::MidiLearnCommit::Add);
        engine.control().mappingsChanged();
        return id;
    }
    json listed(const std::string& id) {
        for (const json& m : ok("midi.list_mappings").at("mappings")) {
            if (m.at("id") == id) {
                return m;
            }
        }
        return json();
    }
};

std::string verdict(const api::CallResult& r) { return r.result.at("liveness").at("verdict").get<std::string>(); }

} // namespace

TEST_CASE("a mapping the tools make moves a macro knob, and is the same after save and reload", "[live-tools][adr3320]") {
    Rig rig;
    const std::string id = rig.ok("midi.add_mapping", {{"number", 1}, {"parameter", "macros/drive"}, {"curve", "linear"}})
                               .at("id");
    rig.cc(1, 127);
    CHECK(rig.base("macros/drive") == Approx(1.0f));
    rig.cc(1, 0);
    CHECK(rig.base("macros/drive") == Approx(0.0f));
    const json before = rig.listed(id);
    CHECK(before.at("madeBy") == "assistant");
    CHECK(before.at("state") == "active");
    rig.saved();

    app::Engine reloaded(app::EngineMode::Offline);
    reloaded.setLiveControl(false);
    REQUIRE(reloaded.loadProject(rig.file()).has_value());
    const control::MidiBinding* again = reloaded.control().map().findMidi(id);
    REQUIRE(again != nullptr);
    CHECK(control::midiMadeByAssistant(*again));
    CHECK(control::midiMappingsBlock(reloaded.control().map()) == control::midiMappingsBlock(rig.engine.control().map()));
    FixedStepClock clock(60.0);
    reloaded.control().injectMidi(std::array<std::uint8_t, 3>{0xB0, 1, 127});
    for (int i = 0; i < 2; ++i) {
        reloaded.update(reloaded.tick(clock));
    }
    CHECK(reloaded.params().find("macros/drive")->baseComponent(0) == Approx(1.0f));
}

TEST_CASE("ranges, notes, pitch bend and pressure reach their targets", "[live-tools][adr3320]") {
    Rig rig;
    rig.ok("midi.add_mapping", {{"number", 7}, {"parameter", "lights/sun/intensity"}, {"min", 2.0}, {"max", 10.0},
                                {"midiChannel", 2}});
    rig.cc(7, 127, 0); // channel 1: not this mapping's
    CHECK(rig.base("lights/sun/intensity") == Approx(2.0f));
    rig.cc(7, 127, 1);
    CHECK(rig.base("lights/sun/intensity") == Approx(10.0f));
    rig.ok("midi.add_mapping", {{"kind", "note"}, {"number", 48}, {"numberHigh", 59}, {"control", "keys"},
                                {"velocity", false}});
    rig.ok("midi.add_mapping", {{"kind", "pitchBend"}, {"control", "bend"}});
    rig.ok("midi.add_mapping", {{"kind", "pressure"}, {"control", "push"}, {"invert", true}});
    rig.engine.control().injectMidi(std::array<std::uint8_t, 3>{0x90, 50, 100});
    rig.engine.control().injectMidi(std::array<std::uint8_t, 3>{0xE0, 0x7F, 0x7F});
    rig.engine.control().injectMidi(std::array<std::uint8_t, 2>{0xD0, 127});
    rig.frames();
    CHECK(rig.signal("control.keys") == Approx(1.0f));
    CHECK(rig.signal("control.bend") == Approx(1.0f));
    CHECK(rig.signal("control.push") == Approx(0.0f));
}

TEST_CASE("a route from a control channel is possible once the channel is declared", "[live-tools][adr3320]") {
    Rig rig;
    const json route{{"source", "control.intensity"}, {"target", "lights/sun/intensity"}, {"amount", 1.0}};
    CHECK_FALSE(rig.call("modulation.create", route).success);
    rig.ok("midi.set_channel", {{"name", "intensity"}, {"rest", 0.5}});
    rig.frames();
    CHECK(rig.signal("control.intensity") == Approx(0.5f));
    rig.ok("modulation.create", route);
    rig.ok("midi.add_mapping", {{"number", 20}, {"control", "intensity"}});
    rig.cc(20, 127);
    CHECK(rig.signal("control.intensity") == Approx(1.0f));
    CHECK(rig.saved().at("control").at("channels").at(0).at("name") == "intensity");
    CHECK(rig.refused("midi.remove_channel", {{"name", "intensity"}}).find("lights/sun/intensity") != std::string::npos);
    // A channel that is removed is not saved anywhere.
    rig.ok("midi.set_channel", {{"name", "spare"}});
    CHECK(rig.saved().dump().find("spare") != std::string::npos);
    rig.ok("midi.remove_channel", {{"name", "spare"}});
    CHECK(rig.saved().dump().find("spare") == std::string::npos);
}

TEST_CASE("making a project live switches live signals on without opening an input, and undoes",
          "[live-tools][adr3320]") {
    Rig rig;
    const json route{{"source", "response.level"}, {"target", "lights/sun/intensity"}, {"amount", 1.0}};
    const json noteRoute{{"source", "notes.velocity"}, {"target", "macros/drive"}, {"amount", 1.0}};
    {
        const auto made = rig.call("modulation.create", route);
        REQUIRE(made.success);
        CHECK(verdict(made) == "dead");
        CHECK(made.result.at("liveness").dump().find("project.set_live_mode") != std::string::npos);
        const auto notes = rig.call("modulation.create", noteRoute);
        CHECK(verdict(notes) == "dead");
        const json signals = rig.ok("signal.list", {{"query", "response.level"}}).at("signals");
        CHECK(signals.at(0).contains("cannotRun"));
    }
    const json notLive = rig.saved();
    CHECK_FALSE(notLive.contains("sonic"));
    CHECK_FALSE(rig.engine.liveSonic());

    const json on = rig.ok("project.set_live_mode", {{"live", true}});
    CHECK(on.at("live") == true);
    CHECK(on.at("liveInputRunning") == true);
    CHECK(on.at("audioInput").is_null());
    CHECK(on.at("next").get<std::string>().find("Show setup") != std::string::npos);
    CHECK(rig.engine.liveSonic());
    CHECK(rig.engine.liveSonicFromEdit());
    CHECK_FALSE(rig.engine.hasLiveInput());
    CHECK_FALSE(rig.engine.isPlaying());
    for (const json& r : rig.ok("modulation.list").at("routes")) {
        INFO(r.dump());
        CHECK(r.at("liveness").at("verdict") == "live");
    }
    CHECK_FALSE(rig.ok("signal.list", {{"query", "response.level"}}).at("signals").at(0).contains("cannotRun"));
    CHECK(rig.saved().at("sonic").at("live") == true);

    // notes.* move from injected MIDI at once; response.* move once there is audio, which is the person's to open (here
    // the synthetic backend).
    rig.engine.control().injectMidi(std::array<std::uint8_t, 3>{0x90, 60, 100});
    rig.frames();
    CHECK(rig.signal("notes.active") == 1.0f);
    CHECK(rig.signal("notes.velocity") > 0.5f);
    audio::SyntheticCaptureConfig config;
    config.realtime = false;
    auto backend = std::make_unique<audio::SyntheticCapture>(config);
    audio::SyntheticCapture* device = backend.get();
    REQUIRE(rig.engine.useAudioInputBackend(std::move(backend)).has_value());
    float heard = 0.0f;
    for (int i = 0; i < 180 && heard <= 0.0f; ++i) {
        device->pump(6);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        rig.frames(1);
        heard = rig.signal("response.level");
    }
    CHECK(heard > 0.0f);
    rig.engine.stopAudioInput();

    rig.undo(); // the live mode (the synthetic input was not an edit)
    CHECK_FALSE(rig.engine.liveSonic());
    CHECK_FALSE(rig.engine.projectIsLive());
    CHECK_FALSE(rig.saved().contains("sonic"));
    rig.redo();
    CHECK(rig.engine.projectIsLive());
    CHECK(rig.engine.liveSonic());
    CHECK(rig.engine.liveSonicFromEdit());
    CHECK_FALSE(rig.engine.hasLiveInput());
    rig.ok("project.set_live_mode", {{"live", false}});
    CHECK_FALSE(rig.engine.liveSonic());
    CHECK_FALSE(rig.saved().contains("sonic"));
    rig.undo();
    CHECK(rig.engine.liveSonic());
}

TEST_CASE("a person's own switch of live input still opens the saved input; an edit's never does",
          "[live-tools][adr3320]") {
    // The application opens this machine's saved capture device only when this says so.
    CHECK(app::liveSonicOpensSavedInput(false, false, false, "Interface"));
    Rig rig;
    rig.ok("project.set_live_mode", {{"live", true}});
    CHECK(rig.engine.liveSonicFromEdit());
    REQUIRE(rig.engine.setLiveSonic(false).has_value()); // Show setup, off and on again
    REQUIRE(rig.engine.setLiveSonic(true).has_value());
    CHECK_FALSE(rig.engine.liveSonicFromEdit());
}

TEST_CASE("a headless session makes the project live without any input", "[live-tools][adr3320]") {
    Rig rig(app::EngineMode::Offline);
    const json on = rig.ok("project.set_live_mode", {{"live", true}});
    CHECK(on.at("liveInputRunning") == false);
    CHECK_FALSE(rig.engine.hasLiveInput());
    const auto made = rig.call("modulation.create", {{"source", "response.level"}, {"target", "lights/sun/intensity"}});
    REQUIRE(made.success);
    CHECK(verdict(made) == "hazard"); // runs when played live, holds still in a render
    CHECK(made.result.at("liveness").dump().find("played live") != std::string::npos);
    CHECK_FALSE(rig.engine.control().status().midiOpen);
}

TEST_CASE("devices, the rig, OSC and app actions are refused", "[live-tools][adr3320]") {
    Rig rig;
    const json good{{"number", 1}, {"parameter", "macros/drive"}};
    const auto with = [&](const char* key, json value) {
        json args = good;
        args[key] = std::move(value);
        return rig.refused("midi.add_mapping", args);
    };
    CHECK(with("device", "1234").find("device") != std::string::npos);
    CHECK(with("deviceName", "Launchpad").find("device") != std::string::npos);
    CHECK(with("source", "Launchpad").find("device") != std::string::npos);
    CHECK(with("action", "transport.play").find("app action") != std::string::npos);
    CHECK(with("action", "live.next-scene").find("app action") != std::string::npos);
    CHECK(with("scope", "rig").find("rig") != std::string::npos);
    CHECK(with("port", 9100).find("OSC") != std::string::npos);
    CHECK(with("bind", "0.0.0.0").find("OSC") != std::string::npos);
    CHECK(with("feedbackHost", "10.0.0.2").find("OSC") != std::string::npos);
    CHECK_FALSE(rig.call("midi.add_mapping", {{"number", 1}, {"kind", "program"}, {"control", "x"}}).success);
    CHECK(rig.engine.control().map().midiUser.empty());
    for (const char* path : {"/control", "/sonic"}) {
        const auto r = rig.call("document.patch",
                                {{"document", "project"},
                                 {"patch", json::array({{{"op", "add"}, {"path", path}, {"value", json::object({{"live", true}})}}})}});
        REQUIRE_FALSE(r.success);
        CHECK((r.error->message + r.error->recovery).find(path == std::string("/sonic") ? "project.set_live_mode" : "midi.") !=
              std::string::npos);
    }
}

TEST_CASE("the person's mappings are changed or taken over only by name", "[live-tools][adr3320]") {
    Rig rig;
    const std::string mine = rig.learn(1, "macros/drive");
    CHECK(rig.listed(mine).at("madeBy") == "person");
    // A scene-scope mapping of the same control to the same place would shadow the project one.
    const json taking{{"number", 1}, {"parameter", "macros/drive"}, {"scope", "scene"}, {"max", 0.5}};
    CHECK(rig.refused("midi.add_mapping", taking).find(mine) != std::string::npos);
    CHECK(rig.listed(mine).at("state") == "active");
    // The same control to another place: both apply, and the result says so.
    const auto beside = rig.call("midi.add_mapping", {{"number", 1}, {"parameter", "lights/sun/intensity"}});
    REQUIRE(beside.success);
    CHECK(rig.listed(mine).at("state") == "active");
    REQUIRE_FALSE(beside.warnings.empty());
    CHECK(beside.warnings.front().message.find(mine) != std::string::npos);
    // Asked for by id: taken over (switched off, not deleted).
    json asked = taking;
    asked["replaces"] = json::array({mine});
    rig.ok("midi.add_mapping", asked);
    CHECK(rig.listed(mine).at("state") != "active");
    rig.undo();
    CHECK(rig.listed(mine).at("state") == "active");

    // Changing or removing it needs its id, and keeps it the person's.
    rig.ok("midi.set_mapping", {{"id", mine}, {"max", 0.25}});
    CHECK(rig.listed(mine).at("madeBy") == "person");
    rig.ok("midi.remove_mapping", {{"id", mine}});
    CHECK(rig.listed(mine).is_null());
    rig.undo();
    CHECK(rig.listed(mine).at("max") == Approx(0.25));

    // An assistant mapping the person then edits becomes theirs.
    const std::string theirs = rig.ok("midi.add_mapping", {{"number", 9}, {"parameter", "macros/drive"}}).at("id");
    rig.engine.control().map().findMidi(theirs)->invert = true;
    CHECK(rig.listed(theirs).at("madeBy") == "person");
    CHECK(rig.refused("midi.add_mapping", {{"number", 9}, {"parameter", "macros/drive"}, {"scope", "scene"}})
              .find(theirs) != std::string::npos);

    // The rig is never written, not even to make room.
    control::MidiBinding rigged;
    rigged.id = "m-rig";
    rigged.scope = control::MidiScope::Rig;
    rigged.number = 30;
    rigged.target.parameter = "macros/drive";
    rig.engine.control().setRig({rigged});
    rig.frames();
    CHECK(rig.refused("midi.add_mapping", {{"number", 30}, {"parameter", "macros/drive"}}).find("m-rig") !=
          std::string::npos);
    CHECK_FALSE(rig.call("midi.set_mapping", {{"id", "m-rig"}, {"max", 0.1}}).success);
    CHECK_FALSE(rig.call("midi.remove_mapping", {{"id", "m-rig"}}).success);
    CHECK(rig.engine.control().rig().size() == 1);
}

TEST_CASE("undo and a rollback leave the person's later mappings alone", "[live-tools][adr3320]") {
    Rig rig;
    const json before = ai::SnapshotStore::captureDocument(rig.engine);
    const std::string ours = rig.ok("midi.add_mapping", {{"number", 1}, {"parameter", "macros/drive"}}).at("id");
    const std::string learned = rig.learn(40, "lights/sun/intensity");
    rig.undo();
    CHECK(rig.listed(ours).is_null());
    CHECK(rig.listed(learned).at("madeBy") == "person");
    rig.redo();
    CHECK(rig.listed(ours).at("madeBy") == "assistant");
    CHECK(rig.listed(learned).at("state") == "active");
    REQUIRE(ai::SnapshotStore::applyDocument(rig.engine, before).has_value());
    CHECK(rig.listed(ours).is_null());
    CHECK(rig.listed(learned).at("state") == "active");
}

TEST_CASE("the live tools are refused during a show, and listing is not", "[live-tools][adr3320]") {
    Rig rig(app::EngineMode::Live, api::HostPolicy::Live);
    rig.host.setShowState([] {
        api::ShowState s;
        s.active = true;
        s.reasons.push_back(api::ShowReason::Output);
        return s;
    });
    for (const auto& [tool, args] : std::vector<std::pair<std::string, json>>{
             {"project.set_live_mode", {{"live", true}}},
             {"midi.add_mapping", {{"number", 1}, {"parameter", "macros/drive"}}},
             {"midi.set_mapping", {{"id", "x"}}},
             {"midi.remove_mapping", {{"id", "x"}}},
             {"midi.add_key_mappings", {{"from", 21}, {"to", 22}, {"control", "k_{note}"}}},
             {"modulation.create_many", {{"routes", json::array({{{"source", "audio.bass"}, {"target", "lights/sun/intensity"}}})}}},
             {"midi.set_channel", {{"name", "a"}}},
             {"midi.remove_channel", {{"name", "a"}}}}) {
        const auto r = rig.call(tool, args);
        INFO(tool);
        REQUIRE_FALSE(r.success);
        CHECK(r.error->message.find("live show") != std::string::npos);
    }
    rig.ok("midi.list_mappings");
}

TEST_CASE("a project that uses none of this saves as before", "[live-tools][adr3320]") {
    Rig rig;
    const json saved = rig.saved();
    CHECK_FALSE(saved.contains("sonic"));
    CHECK_FALSE(saved.contains("control"));
    CHECK(rig.engine.projectBlock("midiMappings").is_null());
    CHECK(rig.engine.projectBlock("sonic").is_null());
}

namespace {

// 88 point lights, a macro knob for each key of a piano, and the three targets each key's routes drive.
struct Piano {
    static constexpr int kFirst = 21;
    static constexpr int kLast = 108;
    Rig rig;

    Piano() {
        json lights = json::array();
        json knobs = json::array();
        for (int n = kFirst; n <= kLast; ++n) {
            lights.push_back({{"name", fmt::format("l{}", n)}, {"type", "point"}, {"position", {0.0, 1.0, 0.0}},
                              {"intensity", 1.0}, {"range", 5.0}});
            knobs.push_back({{"name", fmt::format("key_{}", n)}, {"default", 0.0}}); // a key at rest is 0
        }
        rig.ok("document.patch", {{"document", "scene"},
                                  {"patch", json::array({{{"op", "replace"}, {"path", "/lights"}, {"value", lights}}})}});
        rig.ok("signal.create_source", {{"kind", "macro"}, {"name", "keys"}, {"settings", {{"knobs", knobs}}}});
        rig.frames();
    }
    static std::vector<std::string> targets(int note) {
        return {fmt::format("lights/l{}/intensity", note), fmt::format("lights/l{}/range", note),
                fmt::format("lights/l{}/angularSize", note)};
    }
    static json routes() {
        json out = json::array();
        for (int n = kFirst; n <= kLast; ++n) {
            for (const std::string& target : targets(n)) {
                out.push_back({{"source", fmt::format("macro.key_{}", n)}, {"target", target}, {"amount", 2.0}});
            }
        }
        return out;
    }
    std::vector<float> values() {
        std::vector<float> out;
        for (int n = kFirst; n <= kLast; ++n) {
            for (const std::string& target : targets(n)) {
                const params::IParameter* p = rig.engine.params().find(target);
                REQUIRE(p != nullptr);
                out.push_back(p->finalComponent(0));
            }
        }
        return out;
    }
    void note(int number, bool down) {
        rig.engine.control().injectMidi(std::array<std::uint8_t, 3>{static_cast<std::uint8_t>(down ? 0x90 : 0x80),
                                                                    static_cast<std::uint8_t>(number),
                                                                    static_cast<std::uint8_t>(down ? 127 : 0)});
    }
    // Exactly the targets of `held` have moved from `rest`.
    void checkMoved(const std::vector<float>& rest, const std::vector<int>& held) {
        const std::vector<float> now = values();
        std::vector<std::string> wrong;
        for (int n = kFirst; n <= kLast; ++n) {
            const bool down = std::find(held.begin(), held.end(), n) != held.end();
            for (std::size_t t = 0; t < 3; ++t) {
                const std::size_t i = static_cast<std::size_t>(n - kFirst) * 3 + t;
                if ((std::abs(now[i] - rest[i]) > 1e-4f) != down) {
                    wrong.push_back(fmt::format("{} {} -> {}", targets(n)[t], rest[i], now[i]));
                }
            }
        }
        INFO(fmt::format("{}", fmt::join(wrong, "; ")));
        CHECK(wrong.empty());
    }
    double millisecondsPerFrame(int frames) {
        const auto start = std::chrono::steady_clock::now();
        rig.frames(frames);
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / frames;
    }
};

} // namespace

TEST_CASE("each of 88 piano keys drives its own effects, set up in two calls", "[live-tools][adr3320]") {
    Piano piano;
    Rig& rig = piano.rig;
    const double bare = piano.millisecondsPerFrame(200);

    const json mapped = rig.ok("midi.add_key_mappings",
                               {{"from", 21}, {"to", 108}, {"parameter", "macros/key_{note}"}});
    CHECK(mapped.at("added") == 88);
    CHECK(mapped.at("mappings").at(39).at("note") == 60);
    CHECK(mapped.at("mappings").at(39).at("to") == "macros/key_60");
    const auto made = rig.call("modulation.create_many", {{"routes", Piano::routes()}});
    REQUIRE(made.success);
    CHECK(made.result.at("added") == 264);
    CHECK(made.result.at("live") == 264);
    CHECK(made.result.at("notLive").empty());
    CHECK(rig.engine.control().map().midiUser.size() == 88);
    rig.frames();
    const std::vector<float> rest = piano.values();
    const int routesBefore = rig.ok("modulation.list").at("total").get<int>() - 264;

    piano.note(60, true); // a short note
    rig.frames(1);
    piano.note(60, false);
    rig.frames(2);
    piano.checkMoved(rest, {});

    piano.note(60, true); // a held note
    rig.frames(30);
    piano.checkMoved(rest, {60});
    piano.note(60, false);
    rig.frames(2);
    piano.checkMoved(rest, {});

    const std::vector<int> chord{48, 52, 55, 60, 64};
    for (const int n : chord) {
        piano.note(n, true);
    }
    rig.frames(2);
    piano.checkMoved(rest, chord);
    piano.note(55, false); // one key up: the rest of the chord stays
    rig.frames(2);
    piano.checkMoved(rest, {48, 52, 60, 64});
    for (const int n : chord) {
        piano.note(n, false);
    }
    rig.frames(2);
    piano.checkMoved(rest, {});

    std::vector<int> all;
    for (int n = Piano::kFirst; n <= Piano::kLast; ++n) {
        all.push_back(n);
        piano.note(n, true);
    }
    rig.frames(2);
    piano.checkMoved(rest, all);
    const double held = piano.millisecondsPerFrame(200);
    // Every key struck again every frame: the MIDI step at its busiest.
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 100; ++i) {
        for (const int n : all) {
            piano.note(n, i % 2 == 0);
        }
        rig.frames(1);
    }
    const double busy =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / 100.0;
    for (const int n : all) {
        piano.note(n, false);
    }
    rig.frames(2);
    piano.checkMoved(rest, {});
    WARN(fmt::format("frame cost, ms: {:.3f} with no mappings or routes, {:.3f} with 88 keys held, 264 routes, "
                     "{:.3f} with 88 note messages every frame",
                     bare, held, busy));

    // A tap whose two messages arrive within one frame.
    piano.note(60, true);
    piano.note(60, false);
    float highest = 0.0f;
    for (int i = 0; i < 3; ++i) {
        rig.frames(1);
        highest = std::max(highest, rig.engine.params().find("lights/l60/intensity")->finalComponent(0));
    }
    WARN(fmt::format("on and off in one frame: the target reached {} (rest {})", highest, rest[39 * 3]));

    // Saving while a key is held.
    piano.note(60, true);
    rig.frames(2);
    const json saved = rig.saved();
    WARN("saved macros/key_60 while the key is down: "
         << saved.at("parameters").value("macros/key_60", json()).dump());
    piano.note(60, false);
    rig.frames(2);

    rig.undo(); // the routes, one step
    CHECK(rig.ok("modulation.list").at("total") == routesBefore);
    rig.undo(); // the mappings, one step
    CHECK(rig.engine.control().map().midiUser.empty());
}

TEST_CASE("key mappings and bulk routes are all or nothing", "[live-tools][adr3320]") {
    Rig rig;
    const auto before = rig.ok("modulation.list").at("total").get<int>(); // a new project's own routes
    rig.ok("signal.create_source", {{"kind", "macro"},
                                    {"name", "keys"},
                                    {"settings", {{"knobs", json::array({{{"name", "key_60"}}, {{"name", "key_61"}}})}}}});
    CHECK(rig.refused("midi.add_key_mappings", {{"from", 60}, {"to", 62}, {"parameter", "macros/key_{note}"}})
              .find("note 62") != std::string::npos);
    CHECK(rig.engine.control().map().midiUser.empty());
    CHECK_FALSE(rig.call("midi.add_key_mappings", {{"from", 60}, {"to", 61}, {"parameter", "macros/key_60"}}).success);
    CHECK_FALSE(rig.call("midi.add_key_mappings", {{"from", 60}, {"to", 61}, {"control", "k_{note}"}, {"device", "x"}})
                    .success);

    // The person's mapping on one of the keys stops the whole call unless it is named.
    const std::string mine = rig.learn(5, "macros/key_61");
    rig.engine.control().map().findMidi(mine)->kind = control::MidiBindKind::Note;
    rig.engine.control().map().findMidi(mine)->number = 61;
    rig.engine.control().mappingsChanged();
    const json taking{{"from", 60}, {"to", 61}, {"parameter", "macros/key_{note}"}, {"scope", "scene"}};
    CHECK(rig.refused("midi.add_key_mappings", taking).find(mine) != std::string::npos);
    CHECK(rig.engine.control().map().midiUser.size() == 1);
    json asked = taking;
    asked["replaces"] = json::array({mine});
    rig.ok("midi.add_key_mappings", asked);
    CHECK(rig.engine.control().map().midiUser.size() == 3);
    rig.undo();
    CHECK(rig.engine.control().map().midiUser.size() == 1);

    // Channels are declared by the call, and go with its undo.
    rig.ok("midi.add_key_mappings", {{"from", 60}, {"to", 62}, {"control", "tap_{note}"}, {"kind", "noteEvent"}});
    rig.ok("midi.add_key_mappings", {{"from", 70}, {"to", 72}, {"control", "key_{note}"}});
    CHECK(rig.saved().at("control").at("channels").size() >= 3);
    CHECK(rig.ok("signal.list", {{"query", "control.key_71"}}).at("signals").size() == 1);
    rig.undo();
    rig.undo();
    CHECK_FALSE(rig.saved().at("control").contains("channels"));

    const json good{{"source", "macro.key_60"}, {"target", "lights/sun/intensity"}};
    const json bad{{"source", "macro.key_60"}, {"target", "lights/nowhere/intensity"}};
    CHECK(rig.refused("modulation.create_many", {{"routes", json::array({good, bad})}}).find("route 1") !=
          std::string::npos);
    CHECK(rig.ok("modulation.list").at("total") == before);
    // A route that would not run is added and listed with why, as modulation.create does it.
    const json still{{"source", "response.level"}, {"target", "lights/sun/intensity"}};
    const json out = rig.ok("modulation.create_many", {{"routes", json::array({good, still})}});
    CHECK(out.at("added") == 2);
    CHECK(out.at("live") == 1);
    REQUIRE(out.at("notLive").size() == 1);
    CHECK(out.at("notLive").at(0).at("index") == before + 1);
    CHECK(out.at("notLive").at(0).at("reason").get<std::string>().find("project.set_live_mode") != std::string::npos);
    rig.undo();
    CHECK(rig.ok("modulation.list").at("total") == before);
}

TEST_CASE("routes created in bulk can take their depth from a second signal", "[live-tools][adr3320]") {
    Rig rig;
    rig.ok("signal.create_source", {{"kind", "macro"},
                                    {"name", "more"},
                                    {"settings", {{"knobs", json::array({{{"name", "open"}, {"default", 0.0}}})}}}});
    rig.ok("parameter.set", {{"path", "macros/drive"}, {"value", 1.0}});
    const auto before = rig.ok("modulation.list").at("total").get<int>();
    const json route{{"source", "macro.drive"}, {"target", "lights/sun/intensity"}, {"amount", 4.0},
                     {"depthSource", "macro.open"}, {"depthMin", 0.25}, {"depthMax", 1.0}};

    json wrong = route;
    wrong["depthSource"] = "macro.nowhere";
    CHECK(rig.refused("modulation.create_many", {{"routes", json::array({route, wrong})}}).find("route 1") !=
          std::string::npos);
    CHECK(rig.ok("modulation.list").at("total") == before);

    CHECK(rig.ok("modulation.create_many", {{"routes", json::array({route})}}).at("live") == 1);
    const json made = rig.ok("modulation.list").at("routes").back();
    CHECK(made.at("depthSource") == "macro.open");
    const auto value = [&] {
        rig.frames();
        return rig.engine.params().find("lights/sun/intensity")->finalComponent(0);
    };
    CHECK(value() == Approx(3.0f)); // 2 + 4 x 0.25
    rig.ok("parameter.set", {{"path", "macros/open"}, {"value", 1.0}});
    CHECK(value() == Approx(6.0f)); // 2 + 4 x 1
    CHECK(rig.saved().dump().find("\"depthSource\":\"macro.open\"") != std::string::npos);
    rig.undo(); // the knob
    rig.undo(); // the routes, one step
    CHECK(rig.ok("modulation.list").at("total") == before);
}

namespace {

// One MIDI channel-1 message of three bytes, without running a frame.
void send(Rig& rig, int status, int data1, int data2) {
    rig.engine.control().injectMidi(std::array<std::uint8_t, 3>{static_cast<std::uint8_t>(status),
                                                                static_cast<std::uint8_t>(data1),
                                                                static_cast<std::uint8_t>(data2)});
}
void down(Rig& rig, int note, int velocity = 127) { send(rig, 0x90, note, velocity); }
void up(Rig& rig, int note) { send(rig, 0x80, note, 0); }

// A held mapping each for a knob, a range of keys on a channel, a toggle and the sustain pedal; the values after each of
// a fixed series of frames.
std::vector<float> playTaps(Rig& rig) {
    rig.ok("midi.add_mapping", {{"kind", "note"}, {"number", 60}, {"parameter", "macros/drive"}, {"max", 1.0}});
    rig.ok("midi.add_mapping", {{"kind", "note"}, {"number", 36}, {"numberHigh", 47}, {"control", "pads"}});
    rig.ok("midi.add_mapping", {{"kind", "note"}, {"number", 62}, {"control", "latch"}, {"toggle", true}});
    rig.ok("midi.add_mapping", {{"number", 64}, {"control", "pedal"}});
    rig.frames();
    std::vector<float> seen;
    const auto frame = [&] {
        rig.frames(1);
        seen.push_back(rig.base("macros/drive"));
        for (const char* name : {"control.pads", "control.latch", "control.pedal"}) {
            seen.push_back(rig.signal(name));
        }
    };
    down(rig, 60, 64); // 0: a tap inside one frame, at half velocity
    up(rig, 60);
    frame();
    frame();           // 1
    down(rig, 60);     // 2: pressed again before the delayed release: held
    up(rig, 60);
    down(rig, 60);
    frame();
    frame();           // 3
    up(rig, 60);       // 4: an ordinary release is at once
    frame();
    down(rig, 60);     // 5: a tap over two frames, unchanged
    frame();
    up(rig, 60);       // 6
    frame();
    send(rig, 0xB0, 64, 127); // 7: pedal down, several keys tapped, the latch tapped
    down(rig, 60);
    down(rig, 36);
    down(rig, 40);
    down(rig, 62);
    up(rig, 36);
    up(rig, 40);
    up(rig, 60);
    up(rig, 62);
    frame();
    frame();           // 8: the keys are up and the pedal holds their gates; the latch and the pedal stay
    send(rig, 0xB0, 64, 0);
    down(rig, 62);     // 9: the pedal up; the latch off again
    up(rig, 62);
    frame();
    down(rig, 60);     // 10: tapped on the frame before another tap
    up(rig, 60);
    frame();
    down(rig, 60);     // 11
    up(rig, 60);
    frame();
    frame();           // 12
    return seen;
}

} // namespace

TEST_CASE("a tap inside one frame still shows on a held mapping", "[live-tools][adr3320]") {
    Rig first;
    const std::vector<float> seen = playTaps(first);
    const auto at = [&](int frame, int value) { return seen.at(static_cast<std::size_t>(frame * 4 + value)); };
    enum { knob, pads, latch, pedal };
    CHECK(at(0, knob) == Approx(64.0f / 127.0f));
    CHECK(at(1, knob) == 0.0f);
    CHECK(at(2, knob) == Approx(1.0f));
    CHECK(at(3, knob) == Approx(1.0f));
    CHECK(at(4, knob) == 0.0f);
    CHECK(at(5, knob) == Approx(1.0f));
    CHECK(at(6, knob) == 0.0f);
    CHECK(at(7, knob) == Approx(1.0f));
    CHECK(at(7, pads) == Approx(1.0f));
    CHECK(at(7, latch) == Approx(1.0f));
    CHECK(at(7, pedal) == Approx(1.0f));
    CHECK(at(8, knob) == Approx(1.0f)); // ADR-3359: the sustain pedal (CC 64, down here) holds momentary key mappings
    CHECK(at(8, pads) == Approx(1.0f));
    CHECK(at(8, latch) == Approx(1.0f));
    CHECK(at(8, pedal) == Approx(1.0f));
    CHECK(at(9, knob) == 0.0f); // the pedal came up: what it held is let go
    CHECK(at(9, pads) == 0.0f);
    CHECK(at(9, latch) == 0.0f);
    CHECK(at(10, knob) == Approx(1.0f));
    CHECK(at(11, knob) == Approx(1.0f));
    CHECK(at(12, knob) == 0.0f);
    Rig second;
    CHECK(playTaps(second) == seen);
}

TEST_CASE("a save while a key is held keeps the knob's value from before the key", "[live-tools][adr3320]") {
    Rig rig;
    rig.ok("midi.add_mapping", {{"kind", "note"}, {"number", 60}, {"parameter", "macros/drive"}, {"invert", true},
                                {"min", 0.2}, {"max", 0.9}});
    rig.ok("midi.add_mapping", {{"kind", "note"}, {"number", 61}, {"parameter", "macros/drive"}, {"invert", true},
                                {"min", 0.2}, {"max", 0.9}});
    const auto kept = [&] { return rig.saved().at("parameters").value("macros/drive", json(-1.0)).get<double>(); };
    rig.ok("parameter.set", {{"path", "macros/drive"}, {"value", 0.3}}); // the person's choice, not the mapping's rest
    down(rig, 60);
    rig.frames();
    const float held = rig.base("macros/drive");
    REQUIRE(held == Approx(0.2f)); // inverted: a full press is the bottom of the range
    CHECK(kept() == Approx(0.3));
    CHECK(rig.base("macros/drive") == held); // a save changes nothing live
    down(rig, 61); // two keys on one knob, one let go
    rig.frames();
    up(rig, 60);
    rig.frames();
    CHECK(kept() == Approx(0.3));
    up(rig, 61);
    rig.frames();
    CHECK(kept() == Approx(0.9)); // released: what is live is what is saved

    // Set by the person with no key held, and then while one is held.
    rig.ok("parameter.set", {{"path", "macros/drive"}, {"value", 0.45}});
    CHECK(kept() == Approx(0.45));
    down(rig, 60);
    rig.frames();
    rig.ok("parameter.set", {{"path", "macros/drive"}, {"value", 0.6}});
    CHECK(kept() == Approx(0.6));
    up(rig, 60);
    rig.frames();

    // An edit that spans a key press records nothing of the key, so its undo leaves the held knob alone.
    rig.ok("parameter.set", {{"path", "macros/drive"}, {"value", 0.3}});
    const json txn = rig.ok("transaction.begin", {{"label", "Brighter"}});
    api::CallOptions inside;
    inside.transaction = txn.at("id").get<std::string>();
    REQUIRE(rig.s->call("parameter.set", {{"path", "lights/sun/intensity"}, {"value", 5.0}}, inside).success);
    down(rig, 60);
    rig.frames();
    rig.ok("transaction.commit", {{"id", txn.at("id")}});
    rig.undo();
    CHECK(rig.base("lights/sun/intensity") == Approx(2.0f));
    CHECK(rig.base("macros/drive") == Approx(0.2f));
    up(rig, 60);
}

// ---- playing while somebody else edits (ADR-3342) ---------------------------------------------------------------

namespace {

void heldKeyOnDrive(Rig& rig) {
    rig.ok("midi.add_mapping", {{"kind", "note"}, {"number", 60}, {"parameter", "macros/drive"}, {"velocity", false},
                                {"curve", "linear"}});
    rig.ok("parameter.set", {{"path", "macros/drive"}, {"value", 0.25}});
}

} // namespace

TEST_CASE("releasing a key leaves a value that was set since the press", "[live-tools][adr3342]") {
    Rig rig;
    heldKeyOnDrive(rig);
    down(rig, 60);
    rig.frames();
    REQUIRE(rig.base("macros/drive") == Approx(1.0f));
    rig.ok("parameter.set", {{"path", "macros/drive"}, {"value", 0.8}}); // an agent, or the person on the panel
    up(rig, 60);
    rig.frames();
    CHECK(rig.base("macros/drive") == Approx(0.8f));
    CHECK(rig.saved().at("parameters").value("macros/drive", json(-1.0)).get<double>() == Approx(0.8));

    // With nothing set since, a release writes the mapping's rest as before.
    down(rig, 60);
    rig.frames();
    up(rig, 60);
    rig.frames();
    CHECK(rig.base("macros/drive") == Approx(0.0f));

    // A tap: pressed and released inside one frame, the value set before the gate closes on the next.
    down(rig, 60);
    up(rig, 60);
    rig.frames(1);
    rig.ok("parameter.set", {{"path", "macros/drive"}, {"value", 0.6}});
    rig.frames(1);
    CHECK(rig.base("macros/drive") == Approx(0.6f));
}

TEST_CASE("a knob gliding over a held key's parameter is part of what is played, not an edit", "[live-tools][adr3342]") {
    Rig rig;
    heldKeyOnDrive(rig);
    rig.ok("midi.add_mapping", {{"number", 1}, {"parameter", "macros/drive"}, {"smoothMs", 2000.0}, {"curve", "linear"}});
    const auto kept = [&] { return rig.saved().at("parameters").value("macros/drive", json(-1.0)).get<double>(); };
    down(rig, 60);
    rig.frames();
    rig.cc(1, 0); // glides down from the pressed value
    rig.frames(3);
    const float falling = rig.base("macros/drive");
    REQUIRE(falling < 0.999f);
    REQUIRE(falling > 0.3f);
    CHECK(kept() == Approx(0.25));
    rig.cc(1, 127); // and back up
    rig.frames(3);
    REQUIRE(rig.base("macros/drive") > falling);
    CHECK(kept() == Approx(0.25));
    CHECK(rig.base("macros/drive") > falling); // a save changes nothing live
}

TEST_CASE("a rollback point taken while a key is held does not keep the key's value", "[live-tools][adr3342]") {
    Rig rig;
    heldKeyOnDrive(rig);
    down(rig, 60);
    rig.frames();
    REQUIRE(rig.base("macros/drive") == Approx(1.0f));
    const json point = ai::SnapshotStore::captureDocument(rig.engine);
    CHECK(point.at("parameters").value("macros/drive", json(-1.0)).get<double>() == Approx(0.25));
    CHECK(rig.base("macros/drive") == Approx(1.0f)); // taking it changes nothing live

    const json txn = rig.ok("transaction.begin", {{"label", "Brighter"}});
    api::CallOptions inside;
    inside.transaction = txn.at("id").get<std::string>();
    REQUIRE(rig.s->call("parameter.set", {{"path", "lights/sun/intensity"}, {"value", 5.0}}, inside).success);
    up(rig, 60);
    rig.frames();
    rig.ok("transaction.rollback", {{"id", txn.at("id")}});
    rig.frames();
    CHECK(rig.base("lights/sun/intensity") == Approx(2.0f));
    CHECK(rig.base("macros/drive") == Approx(0.25f));
}

TEST_CASE("a slider gesture rolled back over a held key puts the value from before the key", "[live-tools][adr3342]") {
    Rig rig;
    heldKeyOnDrive(rig);
    down(rig, 60);
    rig.frames();
    rig.sink->beginValues("gesture", {"macros/drive"});
    up(rig, 60);
    rig.frames();
    rig.sink->abort();
    CHECK(rig.base("macros/drive") == Approx(0.25f));
}

TEST_CASE("what the show or a scene state writes over a held key stays at the release", "[live-tools][adr3342]") {
    Rig rig;
    heldKeyOnDrive(rig);
    const auto kept = [&] { return rig.saved().at("parameters").value("macros/drive", json(-1.0)).get<double>(); };
    const auto write = [&](float value) {
        params::Preset preset;
        preset.values["macros/drive"] = {value};
        rig.engine.keyWrites().write(rig.engine.params(), preset,
                                     [&] { rig.engine.params().find("macros/drive")->setBaseComponent(0, value); });
    };
    down(rig, 60);
    rig.frames();
    write(0.5f); // a cue
    up(rig, 60);
    rig.frames();
    CHECK(rig.base("macros/drive") == Approx(0.5f));
    CHECK(kept() == Approx(0.25)); // the cue's value is the show's; yours is still the one from before the key

    down(rig, 60);
    rig.frames();
    rig.engine.keyWrites().keep("macros/drive"); // a scene state run by hand: its values are yours
    rig.engine.params().find("macros/drive")->setBaseComponent(0, 0.8f);
    up(rig, 60);
    rig.frames();
    CHECK(rig.base("macros/drive") == Approx(0.8f));
    CHECK(kept() == Approx(0.8));
}

// ---- playing while an agent works (ADR-3342): the performance layer ---------------------------------------------

namespace {

// Studio's assistant on an engine somebody is playing: a knob on CC 1 and a key, note 60, both on the drive macro.
struct Apart : Rig {
    Apart() : Rig(app::EngineMode::Live, api::HostPolicy::Authoring, api::ClientKind::StudioAgent, true) {
        ok("midi.add_mapping", {{"number", 1}, {"parameter", "macros/drive"}, {"curve", "linear"}});
        ok("midi.add_mapping", {{"kind", "note"}, {"number", 60}, {"parameter", "macros/drive"}, {"velocity", false},
                                {"curve", "linear"}});
        ok("parameter.set", {{"path", "macros/drive"}, {"value", 0.25}});
        finish(); // the setup is not the work under test
    }
    float shown() {
        const params::IParameter* p = engine.params().find("macros/drive");
        REQUIRE(p != nullptr);
        return p->finalComponent(0);
    }
    // The assistant starts working: it looks at the project.
    json look() { return ok("parameter.get", {{"paths", json::array({"macros/drive"})}}); }
    // The quiet time passes.
    void finish() {
        engine.setAgentQuietSeconds(0.0);
        frames();
        engine.setAgentQuietSeconds(30.0);
    }
    void osc(const std::string& address, std::vector<control::OscArg> args = {}) {
        control::OscMessage m;
        m.address = "/avgen/" + address;
        m.args = std::move(args);
        engine.control().injectOsc(std::move(m));
        frames();
    }
    // A parameter.set inside an open transaction.
    void setIn(const json& txn, const std::string& path, double value) {
        api::CallOptions o;
        o.transaction = txn.at("id").get<std::string>();
        const auto r = s->call("parameter.set", {{"path", path}, {"value", value}}, o);
        INFO((r.error ? r.error->message : std::string("ok")));
        REQUIRE(r.success);
    }
    std::string copy() {
        const fs::path to = root / "piece" / "copy.json";
        REQUIRE(engine.writeProjectCopy(to).has_value());
        std::ifstream in(to);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
};

} // namespace

TEST_CASE("what an agent reads does not change while a key is held and a knob turned", "[live-tools][adr3342]") {
    Apart rig;
    const json before = rig.look();
    rig.cc(1, 127);
    CHECK(rig.shown() == Approx(1.0f)); // the picture answers
    CHECK(rig.base("macros/drive") == Approx(0.25f));
    rig.cc(1, 0);
    down(rig, 60);
    rig.frames();
    CHECK(rig.shown() == Approx(1.0f));
    CHECK(rig.base("macros/drive") == Approx(0.25f));
    const json after = rig.look();
    CHECK(after.dump().find("held back: live input") != std::string::npos);
    CHECK(after.at("parameters").at(0).at("value") == before.at("parameters").at(0).at("value"));
    up(rig, 60);
    rig.frames();
    CHECK(rig.shown() == Approx(0.0f)); // back to where the knob is
}

TEST_CASE("a render copy is the same with and without playing", "[live-tools][adr3342]") {
    Apart rig;
    rig.look();
    const std::string quiet = rig.copy();
    rig.cc(1, 127);
    down(rig, 60);
    rig.frames();
    CHECK(rig.copy() == quiet);
}

TEST_CASE("save, undo and rollback hold nothing that was played", "[live-tools][adr3342]") {
    Apart rig;
    const json clean = rig.saved().at("parameters");
    const json txn = rig.ok("transaction.begin", {{"label", "work"}});
    rig.cc(1, 127);
    down(rig, 60);
    rig.frames();
    rig.setIn(txn, "lights/sun/intensity", 5.0);
    CHECK(rig.base("macros/drive") == Approx(0.25f));
    rig.ok("transaction.commit", {{"id", txn.at("id")}});
    CHECK(rig.saved().at("parameters").value("macros/drive", json()) == clean.value("macros/drive", json()));
    rig.undo();
    CHECK(rig.base("macros/drive") == Approx(0.25f));
    CHECK(rig.base("lights/sun/intensity") == Approx(2.0f));
    rig.redo();
    const json second = rig.ok("transaction.begin", {{"label", "again"}});
    rig.setIn(second, "lights/sun/intensity", 7.0);
    rig.ok("transaction.rollback", {{"id", second.at("id")}});
    rig.frames();
    CHECK(rig.base("macros/drive") == Approx(0.25f));
    CHECK(rig.base("lights/sun/intensity") == Approx(5.0f));
    CHECK(rig.shown() == Approx(1.0f)); // still playing
    up(rig, 60);
}

TEST_CASE("a value an agent sets stays when a key is tapped, and wins on screen over the knob before it",
          "[live-tools][adr3342]") {
    Apart rig;
    rig.look();
    rig.cc(1, 127);
    rig.ok("parameter.set", {{"path", "macros/drive"}, {"value", 0.8}});
    rig.frames();
    CHECK(rig.shown() == Approx(0.8f));
    down(rig, 60);
    up(rig, 60);
    rig.frames(4);
    CHECK(rig.base("macros/drive") == Approx(0.8f));
    CHECK(rig.shown() == Approx(0.8f));
    rig.finish();
    CHECK(rig.base("macros/drive") == Approx(0.8f));
    REQUIRE(rig.engine.playedApart().result.theirs.size() == 1);
    CHECK(rig.engine.playedApart().result.theirs.front() == "macros/drive");
}

TEST_CASE("when the agent finishes a knob's position is kept and a held key is let go", "[live-tools][adr3342]") {
    Apart rig;
    rig.look();
    rig.cc(1, 64);
    const float knob = rig.shown();
    down(rig, 60);
    rig.frames();
    rig.finish();
    CHECK_FALSE(rig.engine.playingApart());
    CHECK(rig.base("macros/drive") == Approx(knob));
    CHECK(rig.shown() == Approx(knob));
    CHECK(rig.engine.playedApart().result.kept == 1);
    up(rig, 60); // the key that was held all along: its release writes nothing
    rig.frames(4);
    CHECK(rig.base("macros/drive") == Approx(knob));
    down(rig, 60); // and it plays as usual again
    rig.frames();
    CHECK(rig.base("macros/drive") == Approx(1.0f));
    up(rig, 60);
}

TEST_CASE("a key held when the agent starts is taken out of what the agent sees", "[live-tools][adr3342]") {
    Apart rig;
    down(rig, 60);
    rig.frames();
    REQUIRE(rig.base("macros/drive") == Approx(1.0f));
    rig.look();
    CHECK(rig.base("macros/drive") == Approx(0.25f));
    rig.frames();
    CHECK(rig.shown() == Approx(1.0f));
    up(rig, 60);
    rig.frames();
    CHECK(rig.shown() == Approx(0.25f));
}

TEST_CASE("app actions, preset recall, state changes and transport wait while an agent works",
          "[live-tools][adr3342]") {
    Apart rig;
    control::MidiBinding play;
    play.scope = control::MidiScope::Project;
    play.number = 30;
    play.target.action = control::MidiAction::TransportPlay;
    (void)control::commitMidiLearn(rig.engine.control().map(), rig.engine.midiSceneKey(), play,
                                   control::MidiLearnCommit::Add);
    rig.engine.control().mappingsChanged();
    rig.look();
    const std::uint64_t fired = rig.engine.control().actionsFired();
    rig.cc(30, 127);
    CHECK(rig.engine.control().actionsFired() == fired);
    rig.osc("transport/play");
    CHECK_FALSE(rig.engine.isPlaying());
    rig.osc("preset/recall", {std::string("any")});
    rig.osc("state/go", {std::string("any")});
    CHECK(rig.engine.heldBack() == 4);
    rig.osc("param/macros/drive", {0.9f});
    CHECK(rig.base("macros/drive") == Approx(0.25f));
    CHECK(rig.shown() == Approx(0.9f));
    rig.finish();
    rig.cc(30, 0);
    rig.cc(30, 127); // no agent: the action fires as before
    CHECK(rig.engine.control().actionsFired() == fired + 1);
}

TEST_CASE("an agent's read of a live signal says it is held back", "[live-tools][adr3342]") {
    Apart rig;
    rig.ok("midi.add_mapping", {{"number", 2}, {"control", "intensity"}});
    rig.cc(2, 127);
    CHECK(rig.signal("control.intensity") == Approx(1.0f)); // the picture has it
    const json read = rig.ok("signal.list", {{"query", "control.intensity"}});
    CHECK(read.at("signals").at(0).at("value") == "held back: live input");
}

TEST_CASE("the person's own edit during agent work stays", "[live-tools][adr3342]") {
    Apart rig;
    rig.look();
    rig.cc(1, 127);
    rig.engine.params().find("macros/drive")->setBaseComponent(0, 0.5f); // the panel
    rig.frames();
    CHECK(rig.shown() == Approx(0.5f));
    rig.cc(1, 0); // playing on after the edit moves the picture, not the edit
    CHECK(rig.shown() == Approx(0.0f));
    CHECK(rig.base("macros/drive") == Approx(0.5f));
    rig.finish();
    CHECK(rig.base("macros/drive") == Approx(0.5f));
}

TEST_CASE("Studio's task holding the writer keeps playing apart, and the status line says so once something is played",
          "[live-tools][adr3342]") {
    Apart rig;
    rig.engine.setAgentWriter(true);
    rig.engine.setAgentQuietSeconds(0.0);
    const auto line = [&rig] {
        ui::studio::PlayingFacts f;
        f.apart = rig.engine.playingApart();
        f.played = rig.engine.performance().played();
        f.heldBack = rig.engine.heldBack();
        return ui::studio::playingLine(f);
    };
    const std::string says = "Keys and knobs don't change the project while the assistant works";
    rig.frames();
    REQUIRE(rig.engine.playingApart());
    CHECK(line().empty()); // nothing has been played
    rig.cc(99, 64);        // a control nothing is mapped to
    CHECK(line().empty());
    rig.cc(1, 127);
    CHECK(rig.base("macros/drive") == Approx(0.25f));
    CHECK(line() == says);
    rig.engine.setAgentWriter(false);
    rig.frames();
    CHECK(rig.base("macros/drive") == Approx(1.0f));
    CHECK(line().empty());
    rig.engine.setAgentWriter(true); // the next work starts with nothing played
    rig.frames();
    CHECK(line().empty());
    rig.osc("transport/play"); // held back
    CHECK(line() == says + " (1 scene or transport press ignored)");
    rig.engine.setAgentWriter(false);
    rig.frames();
    ui::studio::PlayingFacts facts;
    facts.kept = 2;
    facts.theirs = {"Drive"};
    CHECK(ui::studio::playingLine(facts) == "Kept 2 knob positions; the assistant's value stayed for Drive");
}

// ---- the leaks: nothing that is played reaches what an agent sees (ADR-3342) ------------------------------------

namespace {

// A state that moves the sun to 9, entered when control.intensity rises; a knob on CC 2 plays that channel.
void sunOnIntensity(Apart& rig) {
    rig.ok("midi.add_mapping", {{"number", 2}, {"control", "intensity"}});
    params::Preset preset;
    preset.name = "bright";
    preset.values["lights/sun/intensity"] = {9.0f};
    rig.engine.presets().add(preset);
    app::SceneState state;
    state.name = "bright";
    state.preset = "bright";
    state.transition.seconds = 0.0;
    app::StateTrigger trigger;
    trigger.kind = app::TriggerKind::Signal;
    trigger.signal = "control.intensity";
    state.triggers.push_back(trigger);
    rig.engine.states().states.push_back(state);
    rig.frames();
    rig.finish();
}

float sunShown(Apart& rig) { return rig.engine.params().find("lights/sun/intensity")->finalComponent(0); }

double number(const json& read, const std::string& path) {
    for (const json& p : read.at("parameters")) {
        if (p.at("path") == path) {
            const json& v = p.contains("modulatedValue") ? p.at("modulatedValue") : p.at("value");
            REQUIRE(v.is_number());
            return v.get<double>();
        }
    }
    FAIL("no " << path);
    return 0.0;
}

} // namespace

TEST_CASE("a state a live signal triggers changes the picture and not the project", "[live-tools][adr3342]") {
    Apart rig;
    sunOnIntensity(rig);
    rig.look();
    rig.cc(2, 127);
    rig.frames();
    CHECK(sunShown(rig) == Approx(9.0f));
    CHECK(rig.base("lights/sun/intensity") == Approx(2.0f));
    const json read = rig.ok("parameter.get", {{"paths", json::array({"lights/sun/intensity"})}});
    CHECK(number(read, "lights/sun/intensity") == Approx(2.0));
    CHECK(rig.saved().at("parameters").value("lights/sun/intensity", json(2.0)).get<double>() == Approx(2.0));
    // After the agent the picture stays as the state left it, and the save still holds the author's.
    rig.finish();
    CHECK(sunShown(rig) == Approx(9.0f));
    CHECK(rig.saved().at("parameters").value("lights/sun/intensity", json(2.0)).get<double>() == Approx(2.0));
}

TEST_CASE("a state the agent goes to is written to the project", "[live-tools][adr3342]") {
    Apart rig;
    sunOnIntensity(rig);
    rig.look();
    rig.cc(1, 64);
    REQUIRE(rig.engine.goToState("bright", true));
    rig.frames();
    CHECK(rig.base("lights/sun/intensity") == Approx(9.0f));
}

TEST_CASE("an agent reads a macro's signal without the knob being played", "[live-tools][adr3342]") {
    Apart rig;
    rig.look();
    rig.cc(1, 127);
    rig.frames();
    CHECK(rig.signal("macro.drive") == Approx(1.0f)); // the picture has it
    const json read = rig.ok("signal.list", {{"query", "macro.drive"}});
    CHECK(read.at("signals").at(0).at("value").get<double>() == Approx(0.25));
}

TEST_CASE("what an agent sees of the evaluated scene leaves live playing out", "[live-tools][adr3342]") {
    Apart rig;
    rig.ok("midi.add_mapping", {{"number", 3}, {"control", "open"}});
    rig.ok("modulation.create", {{"source", "control.open"}, {"target", "lights/sun/intensity"}, {"amount", 1.0}});
    rig.ok("modulation.create", {{"source", "control.open"}, {"target", "camera/fov"}, {"amount", 1.0}});
    rig.finish();
    const json camera = rig.ok("camera.get").at("effective").at("fovDegrees");
    const json light = rig.ok("lighting.list").at("lights").at(0).at("intensity");
    const json routed = rig.ok("parameter.get", {{"paths", json::array({"lights/sun/intensity"})}});
    rig.cc(3, 127);
    rig.frames();
    REQUIRE(sunShown(rig) > 2.5f); // the picture answers
    CHECK(rig.ok("camera.get").at("effective").at("fovDegrees") == camera);
    CHECK(rig.ok("lighting.list").at("lights").at(0).at("intensity") == light);
    CHECK(number(rig.ok("parameter.get", {{"paths", json::array({"lights/sun/intensity"})}}), "lights/sun/intensity") ==
          Approx(number(routed, "lights/sun/intensity")));
}

TEST_CASE("frame statistics say when they include live playing", "[live-tools][adr3342]") {
    Apart rig;
    rig.host.setPerformanceSource([] {
        ai::PerformanceSnapshot s;
        s.available = true;
        s.fps = 30.0;
        return s;
    });
    CHECK_FALSE(rig.ok("performance.get_stats").contains("includesLivePlaying"));
    rig.cc(1, 127);
    CHECK(rig.ok("performance.get_stats").value("includesLivePlaying", false));
}

TEST_CASE("a read while playing never loads a project on the frame thread", "[live-tools][adr3342]") {
    Apart rig;
    rig.look();
    rig.cc(1, 127);
    rig.frames();
    const std::uint64_t loads = app::Engine::projectLoadsOnThisThread();

    // The assistant asks from its own thread, as Studio's does, while this one runs the frames.
    std::future<api::CallResult> asked =
        std::async(std::launch::async, [&] { return rig.s->call("signal.list", {{"query", "macro."}}); });
    int drawn = 0;
    while (asked.wait_for(std::chrono::milliseconds(2)) != std::future_status::ready) {
        rig.s->pump();
        rig.frames(1);
        ++drawn;
        REQUIRE(drawn < 30000);
    }
    const api::CallResult r = asked.get();
    INFO((r.error ? r.error->message : std::string("ok")));
    CHECK(r.success);
    CHECK(app::Engine::projectLoadsOnThisThread() == loads);

    // And one made on the frame thread itself is answered or put off, never loaded there.
    rig.ok("parameter.set", {{"path", "macros/drive"}, {"value", 0.5}}); // the copy is out of date
    CHECK(app::Engine::projectLoadsOnThisThread() == loads);
    (void)rig.s->call("signal.list", {{"query", "macro."}});
    CHECK(app::Engine::projectLoadsOnThisThread() == loads);
    CHECK(rig.ok("camera.get").is_object()); // asked again until the copy is ready
    CHECK(app::Engine::projectLoadsOnThisThread() == loads);
}

// ---- ADR-3342, as amended: who waits for the copy -----------------------------------------------------------------

TEST_CASE("an agent's read waits for nothing when past messages hold nothing now", "[live-tools][adr3342]") {
    Apart rig;
    rig.cc(1, 127); // played and put back before the assistant arrives
    rig.cc(1, 0);
    rig.ok("midi.add_mapping", {{"number", 2}, {"control", "intensity"}});
    rig.cc(2, 127);
    rig.cc(2, 0);
    rig.finish();
    const api::CallResult r = rig.s->call("parameter.get", {{"paths", json::array({"macros/drive"})}});
    INFO((r.error ? r.error->message : std::string("ok")));
    CHECK(r.success);
    CHECK_FALSE(rig.engine.playingHeard());
}

TEST_CASE("an agent's read waits for nothing while live input runs in silence", "[live-tools][adr3342]") {
    Apart rig;
    rig.ok("project.set_live_mode", {{"live", true}});
    REQUIRE(rig.engine.liveSonic());
    rig.cc(1, 64); // a message has been applied, and put back below
    rig.cc(1, 0);
    rig.finish();
    rig.frames(30);
    const api::CallResult r = rig.s->call("signal.list", {{"query", "macro."}});
    INFO((r.error ? r.error->message : std::string("ok")));
    CHECK(r.success);
}

TEST_CASE("a held key, a knob left turned and a pedalled note are heard until they are let go",
          "[live-tools][adr3342]") {
    Apart rig;
    rig.ok("midi.add_mapping", {{"number", 2}, {"control", "intensity"}});
    rig.ok("project.set_live_mode", {{"live", true}});
    rig.finish();
    rig.look();
    CHECK_FALSE(rig.engine.playingHeard());
    down(rig, 60);
    rig.frames();
    CHECK(rig.engine.playingHeard());
    up(rig, 60);
    rig.frames(120);
    CHECK_FALSE(rig.engine.playingHeard());
    rig.cc(2, 127); // moved and left, on a control channel
    CHECK(rig.engine.playingHeard());
    rig.cc(2, 0);
    rig.frames();
    CHECK_FALSE(rig.engine.playingHeard());
    rig.cc(64, 127); // the pedal keeps a note sounding after its key is up
    down(rig, 72);
    up(rig, 72);
    rig.frames(30);
    CHECK(rig.engine.playingHeard());
    rig.cc(64, 0);
    rig.frames(240);
    CHECK_FALSE(rig.engine.playingHeard());
    rig.cc(1, 127); // moved and left, on a parameter
    CHECK(rig.engine.playingHeard());
}

TEST_CASE("a person's own reads never wait for the copy, and show what is played", "[live-tools][adr3342]") {
    Rig rig(app::EngineMode::Live, api::HostPolicy::Authoring, api::ClientKind::Studio, true);
    rig.ok("midi.add_mapping", {{"number", 1}, {"parameter", "macros/drive"}, {"curve", "linear"}});
    rig.ok("midi.add_mapping", {{"number", 2}, {"control", "intensity"}});
    rig.engine.noteAgentCall(); // an assistant is at work; these calls are the person's
    rig.cc(1, 127);
    rig.cc(2, 127);
    REQUIRE(rig.engine.playingApart());
    REQUIRE(rig.engine.playingHeard());
    const std::uint64_t copies = rig.engine.seenCopiesStarted();
    for (const char* tool : {"parameter.get", "parameter.search", "signal.list", "camera.get", "lighting.list",
                             "scene.get_summary"}) {
        json args = json::object();
        if (std::string(tool) == "parameter.get") {
            args = {{"paths", json::array({"macros/drive"})}};
        } else if (std::string(tool) == "parameter.search") {
            args = {{"query", "macros/drive"}};
        } else if (std::string(tool) == "signal.list") {
            args = {{"query", "control.intensity"}};
        }
        const api::CallResult r = rig.s->call(tool, args);
        INFO(tool << ": " << (r.error ? r.error->message : r.result.dump()));
        CHECK(r.success);
        CHECK(r.result.dump().find("held back") == std::string::npos);
    }
    CHECK(rig.engine.seenCopiesStarted() == copies);
}

// ---- midi.recent_controls (ADR-3440): what the person is touching ----------------------------------------------------

namespace {

void send(Rig& rig, std::initializer_list<std::uint8_t> bytes, const std::string& device = "Desk") {
    const std::vector<std::uint8_t> b(bytes);
    rig.engine.control().injectMidi(b, device);
    rig.frames(1);
}

json recent(Rig& rig, const json& args = json::object()) { return rig.ok("midi.recent_controls", args); }

} // namespace

TEST_CASE("one knob moved is one control, in the words a mapping takes", "[live-tools][midi][adr3440]") {
    Rig rig;
    send(rig, {0xB2, 74, 40});
    send(rig, {0xB2, 74, 12});
    send(rig, {0xB2, 74, 100});
    send(rig, {0xB2, 74, 90});
    const json read = recent(rig);
    CHECK(read.at("listening") == true);
    CHECK(read.at("devices") == json::array({"Desk"}));
    CHECK(read.at("note") == "");
    CHECK(read.at("keys").empty());
    REQUIRE(read.at("controls").size() == 1);
    const json& c = read.at("controls").at(0);
    CHECK(c.at("kind") == "cc");
    CHECK(c.at("number") == 74);
    CHECK(c.at("midiChannel") == 3);
    CHECK(c.at("device") == "Desk");
    CHECK(c.at("value") == 90);
    CHECK(c.at("lowest") == 12);
    CHECK(c.at("highest") == 100);
    CHECK(c.at("endless") == false);
    CHECK(c.at("mappable") == true);
    CHECK(c.at("mappedTo").empty());
    CHECK(c.at("secondsAgo").get<double>() < 5.0);
}

TEST_CASE("two knobs moved are two controls, the newest first", "[live-tools][midi][adr3440]") {
    Rig rig;
    send(rig, {0xB0, 20, 1});
    send(rig, {0xB0, 21, 2});
    send(rig, {0xB0, 20, 3}); // moved last
    send(rig, {0xE0, 0, 96}); // the pitch wheel
    const json controls = recent(rig).at("controls");
    REQUIRE(controls.size() == 3);
    CHECK(controls.at(0).at("kind") == "pitchBend");
    CHECK(controls.at(0).at("value") == 96 * 128);
    CHECK_FALSE(controls.at(0).contains("number"));
    CHECK(controls.at(1).at("number") == 20);
    CHECK(controls.at(1).at("lowest") == 1);
    CHECK(controls.at(1).at("highest") == 3);
    CHECK(controls.at(2).at("number") == 21);
}

TEST_CASE("keys are apart from knobs, and system messages are not listed", "[live-tools][midi][adr3440]") {
    Rig rig;
    send(rig, {0x90, 60, 80});  // held
    send(rig, {0x90, 62, 40});
    send(rig, {0x80, 62, 0});   // let go
    send(rig, {0xD0, 55});      // pressure of the held key
    send(rig, {0xB0, 74, 10});
    send(rig, {0xF8});          // clock
    send(rig, {0xFE});          // active sensing
    send(rig, {0xFA});          // start
    send(rig, {0xB0, 0, 1});    // bank select
    send(rig, {0xC0, 5});       // program change
    send(rig, {0xB0, 123, 0});  // all notes off
    const json read = recent(rig);
    REQUIRE(read.at("controls").size() == 1);
    CHECK(read.at("controls").at(0).at("number") == 74);
    const json& keys = read.at("keys");
    REQUIRE(keys.size() == 3);
    CHECK(keys.at(0).at("kind") == "pressure");
    CHECK(keys.at(1).at("kind") == "note");
    CHECK(keys.at(1).at("number") == 62);
    CHECK(keys.at(1).at("held") == false);
    CHECK(keys.at(1).at("value") == 40);
    CHECK(keys.at(2).at("number") == 60);
    CHECK(keys.at(2).at("held") == true);
}

TEST_CASE("with no device, or nothing moved lately, the answer says so", "[live-tools][midi][adr3440]") {
    Rig rig;
    json read = recent(rig);
    CHECK(read.at("listening") == false);
    CHECK(read.at("devices").empty());
    CHECK(read.at("controls").empty());
    CHECK(read.at("note").get<std::string>().find("No MIDI device") != std::string::npos);

    send(rig, {0xB0, 74, 10});
    control::MidiMonitor& monitor = rig.engine.control().monitor();
    const control::MidiMessage moved = monitor.row(monitor.size() - 1).message;
    monitor.clear();
    monitor.push(moved, rig.engine.control().clockSeconds() - 100.0, 0, false);
    read = recent(rig);
    CHECK(read.at("listening") == true);
    CHECK(read.at("controls").empty());
    CHECK(read.at("note") == "Nothing was moved in the last 30 seconds.");
    CHECK(recent(rig, {{"withinSeconds", 600}}).at("controls").size() == 1);

    rig.engine.control().injectMidiRemoval("Desk");
    rig.frames();
    CHECK(recent(rig).at("listening") == false);
}

TEST_CASE("a control that is already mapped says to what, and by whom", "[live-tools][midi][adr3440]") {
    Rig rig;
    const std::string theirs = rig.learn(74, "macros/drive");
    send(rig, {0xB0, 74, 10});
    send(rig, {0xB0, 75, 10});
    const json controls = recent(rig).at("controls");
    REQUIRE(controls.size() == 2);
    CHECK(controls.at(0).at("mappedTo").empty());
    const json& mapped = controls.at(1).at("mappedTo");
    REQUIRE(mapped.size() == 1);
    CHECK(mapped.at(0).at("id") == theirs);
    CHECK(mapped.at(0).at("target") == "macros/drive");
    CHECK(mapped.at(0).at("madeBy") == "person");
}

TEST_CASE("an endless knob is told from a knob with ends", "[live-tools][midi][adr3440]") {
    const auto one = [](std::initializer_list<int> values) {
        Rig rig;
        for (const int v : values) {
            send(rig, {0xB0, 30, static_cast<std::uint8_t>(v)});
        }
        return recent(rig).at("controls").at(0);
    };
    CHECK(one({1, 1, 127, 127}).at("encoder") == "relative-2c");
    CHECK(one({65, 65, 63}).at("encoder") == "relative-offset");
    CHECK(one({1, 1, 65, 66}).at("encoder") == "relative-sign");
    const json oneWay = one({1, 1, 1});
    CHECK(oneWay.at("endless") == true);
    CHECK_FALSE(oneWay.contains("encoder")); // two kinds send this
    CHECK(one({1, 2, 3, 4, 5}).at("endless") == false); // a knob near the bottom of its travel
    CHECK(one({62, 66, 67}).at("endless") == false);    // a knob turned fast through the middle
    CHECK(one({127, 0, 127, 0}).at("endless") == false); // a button

    control::MidiMonitor monitor; // the panel's "every message" view keeps one row each
    monitor.setCoalesce(false);
    control::MidiMessage m;
    m.kind = control::MidiKind::ControlChange;
    m.data1 = 30;
    m.data2 = 127;
    monitor.push(m, 1.0, 0, false);
    m.data2 = 1;
    monitor.push(m, 1.1, 0, false);
    monitor.push(m, 1.2, 0, false);
    const auto found = control::midiRecentControls(monitor, 2.0, 30.0);
    REQUIRE(found.size() == 1);
    CHECK(found[0].endless);
    CHECK(found[0].encoder == "relative-2c");
    CHECK(found[0].low == 1);
    CHECK(found[0].high == 127);
}

TEST_CASE("a knob moved while an agent works is heard, and still changes nothing saved", "[live-tools][midi][adr3440]") {
    Apart rig;
    rig.look();
    rig.cc(1, 127);
    REQUIRE(rig.engine.playingApart());
    // Answered at the first ask: it reads the controller, not the copy of the project without the playing.
    CHECK(rig.s->call("midi.recent_controls", json::object()).success);
    const json read = recent(rig);
    REQUIRE(read.at("controls").size() == 1);
    CHECK(read.at("controls").at(0).at("number") == 1);
    CHECK(read.at("controls").at(0).at("value") == 127);
    CHECK(read.at("controls").at(0).at("mappedTo").at(0).at("target") == "macros/drive");
    CHECK(rig.engine.playingApart());
    CHECK(rig.base("macros/drive") == Approx(0.25f));
}

TEST_CASE("the knob being touched is mapped to a new macro from the tool's own answer", "[live-tools][midi][adr3440]") {
    Rig rig;
    send(rig, {0xB4, 74, 3});
    const json c = recent(rig).at("controls").at(0);
    rig.ok("signal.create_source",
           {{"kind", "macro"}, {"name", "made"}, {"settings", {{"knobs", json::array({{{"name", "glow"}}})}}}});
    rig.ok("midi.add_mapping", {{"kind", c.at("kind")},
                                {"number", c.at("number")},
                                {"midiChannel", c.at("midiChannel")},
                                {"parameter", "macros/glow"},
                                {"curve", "linear"}});
    send(rig, {0xB4, 74, 127});
    rig.frames();
    CHECK(rig.base("macros/glow") == Approx(1.0f));
    CHECK(recent(rig).at("controls").at(0).at("mappedTo").at(0).at("madeBy") == "assistant");
}

TEST_CASE("the reviewer is not given the recent controls, the orchestrator and engine agent are",
          "[live-tools][midi][adr3440]") {
    ai::ToolRegistry tools;
    api::registerLiveTools(tools);
    REQUIRE(tools.find("midi.recent_controls") != nullptr);
    CHECK(ai::roleMayCall("avgen", "midi.recent_controls", tools));
    CHECK(ai::roleMayCall("engine", "midi.recent_controls", tools));
    CHECK_FALSE(ai::roleMayCall(ai::kReviewerRole, "midi.recent_controls", tools));
}
