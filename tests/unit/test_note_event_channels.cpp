// A control channel's kind is what its bindings make it (ADR-3321): a note mapped as an event reaches the bus even when
// the channel was declared first, a project saved with the wrong kind works on open, and a pulse on a held channel shows
// for one frame. MIDI is injected; no device is opened.

#include "ai/transaction.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "control/control_map.hpp"
#include "control/midi_learn.hpp"
#include "core/time.hpp"
#include "entity/entity.hpp"
#include "scene/composition.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

using namespace avgen;
using Catch::Approx;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct Keys {
    app::Engine engine{app::EngineMode::Live};
    FixedStepClock clock{60.0};
    fs::path dir;

    Keys() {
        static int serial = 0;
        dir = fs::weakly_canonical(testsupport::processTempDir()) / ("note_events_" + std::to_string(++serial));
        fs::remove_all(dir);
        fs::create_directories(dir);
        engine.setLiveControl(false);
    }
    void frame() { engine.update(engine.tick(clock)); }
    void key(int note, bool down, int velocity = 127) {
        engine.control().injectMidi(std::array<std::uint8_t, 3>{static_cast<std::uint8_t>(down ? 0x90 : 0x80),
                                                                static_cast<std::uint8_t>(note),
                                                                static_cast<std::uint8_t>(velocity)});
    }
    float signal(const std::string& name) {
        const auto id = engine.signals().find(name);
        REQUIRE(id.has_value());
        return engine.signals().value(*id);
    }
    bool isEvent(const std::string& name) {
        const auto id = engine.signals().find(name);
        REQUIRE(id.has_value());
        return engine.signals().info(*id).isEvent;
    }
    void map(control::MidiBindKind kind, int note, const std::string& channel) {
        control::MidiBinding b;
        b.scope = control::MidiScope::Project;
        b.kind = kind;
        b.number = note;
        b.target.signal = channel;
        (void)control::commitMidiLearn(engine.control().map(), engine.midiSceneKey(), b, control::MidiLearnCommit::Add);
        engine.control().mappingsChanged();
    }
    // An event is gone from the bus by the end of its frame, so it is heard on a parameter a route writes it to.
    std::string probe;
    void listen(const std::string& signal) {
        for (const params::IParameter* each : engine.params().ordered()) {
            if (each->componentCount() != 1 || !each->flags().modulatable) {
                continue;
            }
            params::IParameter* p = engine.params().find(each->path());
            const float was = p->baseComponent(0);
            p->setBaseComponent(0, 0.0f);
            const bool low = p->baseComponent(0) == 0.0f;
            p->setBaseComponent(0, 1.0f);
            const bool high = p->baseComponent(0) == 1.0f;
            p->setBaseComponent(0, was);
            if (low && high) {
                probe = p->path();
                break;
            }
        }
        REQUIRE_FALSE(probe.empty());
        params::ModRoute route;
        route.source = signal;
        route.target = probe;
        route.op = params::ModOp::Replace;
        engine.modulator().addRoute(route);
        engine.rebind();
    }
    float heard() { return engine.params().find(probe)->finalComponent(0); }
    // What the map says now is on the bus, as an edit of it would leave it.
    void apply() {
        (void)engine.controlSource();
        engine.rebind();
        frame();
    }
};

json read(const fs::path& file) {
    std::ifstream in(file);
    return json::parse(in);
}

// The "event" the saved control source gives `channel`.
bool savedAsEvent(const json& doc, const std::string& channel) {
    for (const json& source : doc.at("sources")) {
        if (source.at("kind") == "control") {
            for (const json& c : source.at("settings").at("channels")) {
                if (c.at("name") == channel) {
                    return c.at("event").get<bool>();
                }
            }
        }
    }
    FAIL("the channel is not saved");
    return false;
}

} // namespace

TEST_CASE("A note mapped as an event reaches the bus on a channel declared first", "[live-tools][adr3321]") {
    Keys k;
    k.engine.control().map().channelRests.push_back(control::ChannelRest{.name = "hit"});
    k.apply(); // the declaration comes first
    k.map(control::MidiBindKind::NoteEvent, 60, "hit");
    k.apply();
    CHECK(k.isEvent("control.hit"));
    k.listen("control.hit");
    k.frame();
    CHECK(k.heard() == 0.0f);
    k.key(60, true);
    k.frame();
    CHECK(k.heard() > 0.5f);
    k.frame();
    CHECK(k.heard() == 0.0f);
}

TEST_CASE("A project saved with an event channel as a held one works on open and saves the right kind",
          "[live-tools][adr3321]") {
    Keys k;
    k.engine.control().map().channelRests.push_back(control::ChannelRest{.name = "hit"});
    k.map(control::MidiBindKind::NoteEvent, 60, "hit");
    k.apply();
    const fs::path file = k.dir / "project.json";
    REQUIRE(k.engine.saveProject(file).has_value());
    json doc = read(file);
    for (json& source : doc.at("sources")) {
        if (source.at("kind") == "control") {
            for (json& c : source.at("settings").at("channels")) {
                c["event"] = false; // as an earlier build saved it
            }
        }
    }
    std::ofstream(file) << doc.dump();

    Keys opened;
    REQUIRE(opened.engine.loadProject(file).has_value());
    opened.frame();
    CHECK(opened.isEvent("control.hit"));
    opened.listen("control.hit");
    opened.key(60, true);
    opened.frame();
    CHECK(opened.heard() > 0.5f);
    const fs::path again = opened.dir / "again.json";
    REQUIRE(opened.engine.saveProject(again).has_value());
    CHECK(savedAsEvent(read(again), "hit"));
}

TEST_CASE("A pulse on a held channel shows for one frame and the held value comes back", "[live-tools][adr3321]") {
    Keys k;
    k.map(control::MidiBindKind::Note, 62, "both");
    k.map(control::MidiBindKind::NoteEvent, 64, "both");
    k.apply();
    CHECK_FALSE(k.isEvent("control.both"));

    SECTION("with nothing held it goes back to rest") {
        k.key(64, true, 90);
        k.frame();
        CHECK(k.signal("control.both") > 0.5f);
        k.frame();
        CHECK(k.signal("control.both") == 0.0f);
    }
    SECTION("over a held key") {
        k.key(62, true, 127);
        k.frame();
        k.frame();
        const float held = k.signal("control.both");
        REQUIRE(held > 0.9f);
        k.key(64, true, 40);
        k.frame();
        CHECK(k.signal("control.both") < held);
        CHECK(k.signal("control.both") > 0.0f);
        k.frame();
        CHECK(k.signal("control.both") == held);
    }
    SECTION("a pulse from a tool, with a rest declared") {
        k.engine.control().map().channelRests.push_back(control::ChannelRest{.name = "both", .rest = 0.25f});
        k.apply();
        k.engine.controlSource().pulse("both", 0.8f);
        k.frame();
        CHECK(k.signal("control.both") == Approx(0.8f));
        k.frame();
        CHECK(k.signal("control.both") == Approx(0.25f));
    }
}

TEST_CASE("A pulse on a declared channel nothing is bound to is not lost", "[live-tools][adr3321]") {
    Keys k;
    k.engine.control().map().channelRests.push_back(control::ChannelRest{.name = "tool", .rest = 0.5f});
    k.apply();
    k.engine.controlSource().pulse("tool", 1.0f);
    k.frame();
    CHECK(k.signal("control.tool") == 1.0f);
    k.frame();
    CHECK(k.signal("control.tool") == 0.5f);
}

TEST_CASE("An OSC event on a channel declared first reaches the bus", "[live-tools][adr3321]") {
    Keys k;
    k.engine.control().map().channelRests.push_back(control::ChannelRest{.name = "bang"});
    control::OscBinding b;
    b.address = "/bang";
    b.event = true;
    b.target.signal = "bang";
    k.engine.control().map().osc.push_back(b);
    k.apply();
    CHECK(k.isEvent("control.bang"));
    k.listen("control.bang");
    control::OscMessage m;
    m.address = "/bang";
    m.args = {1.0f};
    k.engine.control().injectOsc(std::move(m));
    k.frame();
    CHECK(k.heard() > 0.5f);
}

TEST_CASE("The key mapping tool declares no rest for an event signal", "[live-tools][adr3321]") {
    Keys k;
    api::LocalHost host{k.engine};
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::StudioAgent, "test", "1"};
    o.permissions.readRoots = {k.dir};
    o.permissions.writeRoots = {k.dir};
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    auto s = std::move(*made);
    s->pump();
    const auto ok = [&](const std::string& tool, const json& args) {
        const auto r = s->call(tool, args);
        INFO(tool << ": " << (r.error ? r.error->message : std::string("ok")));
        REQUIRE(r.success);
    };
    ok("project.create", {{"path", "piece/"}, {"scene", "empty"}});
    ok("midi.add_key_mappings", {{"from", 60}, {"to", 61}, {"control", "hit_{note}"}, {"kind", "noteEvent"}});
    ok("midi.add_key_mappings", {{"from", 70}, {"to", 70}, {"control", "key_{note}"}});
    CHECK(k.engine.control().map().restFor("hit_60") == nullptr);
    CHECK(k.engine.control().map().restFor("key_70") != nullptr);
    CHECK(k.isEvent("control.hit_60"));
    k.listen("control.hit_60");
    k.key(60, true);
    k.frame();
    CHECK(k.heard() > 0.5f);
}

TEST_CASE("A character walks to the place its key's event chooses", "[live-tools][adr3321]") {
    Keys k;
    const json scene = {
        {"format", "avgen-scene"},
        {"version", 1},
        {"name", "walk"},
        {"nodes", json::array({{{"kind", "group"}, {"name", "walker"}, {"position", {0.0, 0.0, 0.0}}},
                               {{"kind", "group"}, {"name", "mark"}, {"position", {8.0, 0.0, 0.0}}}})},
        {"entities",
         json::array(
             {{{"name", "walker"},
               {"node", "walker"},
               {"gait", {{"walkSpeed", 2.0}}},
               {"behaviors",
                json::array({{{"kind", "decide"},
                              {"name", "decide"},
                              {"hertz", 30},
                              {"margin", 0},
                              {"considerers",
                               json::array({{{"kind", "goal"}, {"name", "go"}, {"subject", "mark"}, {"weight", 0.0},
                                             {"approach", 0.4}, {"dwell", 0.5}},
                                            {{"kind", "idle"}, {"name", "idle"}, {"weight", 0.01}}})}}})}}})}};
    const fs::path file = k.dir / "walk.scene.json";
    std::ofstream(file) << scene.dump();
    const auto loaded = k.engine.loadComposition(file);
    INFO((loaded ? std::string() : loaded.error().message));
    REQUIRE(loaded.has_value());

    k.engine.control().map().channelRests.push_back(control::ChannelRest{.name = "hit"}); // declared, as it was saved
    k.apply();
    k.map(control::MidiBindKind::NoteEvent, 60, "hit");
    k.apply();
    params::ModRoute route;
    route.source = "control.hit";
    route.target = "entity/walker/decide/go/weight";
    route.op = params::ModOp::Replace;
    route.chain.envelope = params::EnvelopeMode::LinearFall; // a tap keeps the weight up while it walks
    route.chain.envelopeFallPerSecond = 0.025f;
    k.engine.modulator().addRoute(route);
    k.engine.rebind();
    const auto at = [&] {
        for (const auto& e : k.engine.composition()->entityWorld().entities()) {
            if (e->desc().name == "walker") {
                return e->state().position().x;
            }
        }
        FAIL("no walker");
        return 0.0f;
    };
    for (int i = 0; i < 60; ++i) {
        k.frame();
    }
    const float before = at();
    k.key(60, true);
    k.frame();
    k.key(60, false);
    for (int i = 0; i < 360; ++i) {
        k.frame();
    }
    CHECK(at() > before + 5.0f);
}
