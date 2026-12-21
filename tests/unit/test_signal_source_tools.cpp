// signal.create_source, signal.set_source, signal.remove_source and the sources signal.list shows: the control panel's
// Sources tab (lfo, noise, random, envelope, timeline, macro) as engine API tools, so an agent that wants a flickering
// light makes a noise source and routes it, instead of keying the light by hand.
//
// Every test drives a real engine through the registry the agent's tools come from. The determinism cases are CPU:
// a noise source routed to a light's intensity gives the value on a seek that it gave on the play.

#include "ai/engine_tools.hpp"
#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "app/edit_capture.hpp"
#include "app/engine.hpp"
#include "app/source_document.hpp"
#include "core/time.hpp"
#include "signals/source.hpp"
#include "support/temp_dir.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <filesystem>
#include <string>
#include <vector>

using namespace avgen;
using Catch::Matchers::WithinAbs;
using nlohmann::json;

namespace {

constexpr const char* kFireScene = R"({ "format": "avgen-scene", "version": 1, "name": "campfire",
  "lights": [ { "name": "fire", "type": "point", "position": [0, 1, 0], "intensity": 4.0 } ],
  "nodes": [ { "kind": "orb", "name": "stone", "position": [0, 0, 0] } ] })";

struct Fixture {
    app::Engine engine{app::EngineMode::Offline};
    ai::ToolRegistry registry;
    ai::ToolContext ctx{engine};

    Fixture() { ai::registerEngineTools(registry); }

    ai::ToolResult call(const std::string& name, json args = json::object()) { return registry.invoke(name, args, ctx); }

    void withFire() { REQUIRE(engine.setCompositionJson(json::parse(kFireScene)).has_value()); }

    json create(const std::string& kind, const std::string& name, json settings = nullptr, json parameters = nullptr) {
        json args{{"kind", kind}, {"name", name}};
        if (!settings.is_null()) {
            args["settings"] = std::move(settings);
        }
        if (!parameters.is_null()) {
            args["parameters"] = std::move(parameters);
        }
        const auto r = call("signal.create_source", args);
        INFO(r.summary);
        REQUIRE(r.success);
        return r.value;
    }

    ai::ToolResult route(const std::string& source, const std::string& target, double amount = 1.0) {
        return call("modulation.create", json{{"source", source}, {"target", target}, {"amount", amount}});
    }
};

// The sources a project starts with (the engine keeps some of its own) are not the tools' to count: these are the ones
// the tools can change.
std::size_t editable(Fixture& f) {
    std::size_t n = 0;
    for (const json& s : f.call("signal.list").value.at("sources")) {
        n += s.at("editable").get<bool>() ? 1 : 0;
    }
    return n;
}

json sourceNamed(Fixture& f, const std::string& name) {
    for (const json& s : f.call("signal.list").value.at("sources")) {
        if (s.at("name") == name) {
            return s;
        }
    }
    return json();
}

float baseOf(app::Engine& engine, const char* path) { return engine.params().find(path)->baseComponent(0); }

} // namespace

TEST_CASE("signal.create_source makes each kind the control panel can, and signal.list shows it", "[ai][tools][sources]") {
    Fixture f;
    for (const char* kind : {"lfo", "noise", "random", "envelope", "timeline", "macro"}) {
        const json made = f.create(kind, std::string("a_") + kind);
        CHECK(made.at("kind") == kind);
        CHECK(made.at("outputs").size() >= 0);
        CHECK(f.engine.sources().find(kind, std::string("a_") + kind) != nullptr);
    }
    // The signals are on the bus the moment the call returns, named as the route's `source` takes them.
    CHECK(f.engine.signals().find("lfo.a_lfo").has_value());
    CHECK(f.engine.signals().find("noise.a_noise").has_value());
    CHECK(f.engine.signals().find("env.a_envelope").has_value());
    CHECK(f.engine.signals().find("timeline.a_timeline").has_value());

    const auto listed = f.call("signal.list", json{{"query", "noise"}});
    REQUIRE(listed.success);
    REQUIRE(listed.value.at("sources").size() == 1);
    const json& entry = listed.value.at("sources").at(0);
    CHECK(entry.at("kind") == "noise");
    CHECK(entry.at("name") == "a_noise");
    CHECK(entry.at("editable") == true);
    CHECK(entry.at("outputs").at(0) == "noise.a_noise");
    CHECK(entry.at("settings").contains("seed"));
    CHECK(entry.at("parameters").at("rate") == 1.0);
    CHECK(editable(f) == 6);
}

TEST_CASE("A created source takes its settings and parameters, and a noise source is seeded from its name",
          "[ai][tools][sources]") {
    Fixture f;
    f.create("lfo", "breath", json{{"shape", "triangle"}}, json{{"rate", 0.25}, {"beatSync", true}, {"beatsPerCycle", 4}});
    auto* lfo = dynamic_cast<signals::LfoSource*>(f.engine.sources().find("lfo", "breath"));
    REQUIRE(lfo != nullptr);
    CHECK(lfo->shape() == signals::LfoShape::Triangle);
    CHECK_THAT(static_cast<double>(baseOf(f.engine, "sources/breath/rate")), WithinAbs(0.25, 1e-6));
    CHECK(baseOf(f.engine, "sources/breath/beatSync") == 1.0f);
    CHECK(baseOf(f.engine, "sources/breath/beatsPerCycle") == 4.0f);

    const json a = f.create("noise", "fire_a");
    const json b = f.create("noise", "fire_b");
    const json again = [] {
        Fixture g;
        return g.create("noise", "fire_a");
    }();
    CHECK(a.at("settings").at("seed") != b.at("settings").at("seed")); // two flames do not wander in step
    CHECK(a.at("settings").at("seed") == again.at("settings").at("seed")); // and a name always gives the same seed
    const json given = f.create("noise", "fire_c", json{{"seed", 7}});
    CHECK(given.at("settings").at("seed") == 7);

    const json timeline = f.create("timeline", "score",
                                   json{{"mode", "event"},
                                        {"keys", json::array({json{{"time", 1.0}, {"value", 1.0}, {"interp", "step"}}})}});
    CHECK(timeline.at("settings").at("mode") == "event");
    CHECK(f.engine.signals().info(*f.engine.signals().find("timeline.score")).isEvent);
    const json macro = f.create("macro", "mood", json{{"knobs", json::array({json{{"name", "warmth"}, {"default", 0.8}}})}});
    CHECK(macro.at("outputs").at(0) == "macro.warmth");
    CHECK_THAT(static_cast<double>(baseOf(f.engine, "macros/warmth")), WithinAbs(0.8, 1e-6));
}

TEST_CASE("signal.create_source refuses what it cannot make, in plain words, and changes nothing", "[ai][tools][sources]") {
    Fixture f;
    f.create("noise", "fire");
    const std::size_t before = f.engine.sources().sources().size();
    const std::size_t paramsBefore = f.engine.params().size();

    const auto refused = [&](json args, ai::ToolErrorCode code, const char* mentions) {
        const auto r = f.call("signal.create_source", std::move(args));
        INFO(r.summary);
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == code);
        CHECK(r.error->message.find(mentions) != std::string::npos);
        CHECK(f.engine.sources().sources().size() == before);
        CHECK(f.engine.params().size() == paramsBefore);
    };
    refused({{"kind", "wave"}, {"name", "x"}}, ai::ToolErrorCode::InvalidArguments, "kind");
    refused({{"kind", "lfo"}, {"name", "Bad Name"}}, ai::ToolErrorCode::InvalidArguments, "name");
    refused({{"kind", "lfo"}, {"name", "fire"}}, ai::ToolErrorCode::Conflict, "already exists"); // another kind, same name
    refused({{"kind", "noise"}, {"name", "fire"}}, ai::ToolErrorCode::Conflict, "already exists");
    refused({{"kind", "noise"}, {"name", "x"}, {"parameters", {{"speed", 2}}}}, ai::ToolErrorCode::InvalidArguments, "no parameter 'speed'");
    refused({{"kind", "noise"}, {"name", "x"}, {"parameters", {{"rate", 500}}}}, ai::ToolErrorCode::OutOfRange, "outside");
    refused({{"kind", "noise"}, {"name", "x"}, {"parameters", {{"smoothness", -1}}}}, ai::ToolErrorCode::OutOfRange, "outside");
    refused({{"kind", "noise"}, {"name", "x"}, {"parameters", {{"rate", "fast"}}}}, ai::ToolErrorCode::InvalidArguments, "number");
    refused({{"kind", "noise"}, {"name", "x"}, {"settings", {{"colour", "red"}}}}, ai::ToolErrorCode::InvalidArguments, "no setting 'colour'");
    refused({{"kind", "noise"}, {"name", "x"}, {"settings", {{"seed", -3}}}}, ai::ToolErrorCode::InvalidArguments, "seed");
    refused({{"kind", "lfo"}, {"name", "x"}, {"settings", {{"shape", "zigzag"}}}}, ai::ToolErrorCode::InvalidArguments, "shape");
    refused({{"kind", "envelope"}, {"name", "x"}, {"settings", {{"trigger", "no.such.signal"}}}}, ai::ToolErrorCode::NotFound, "no signal named");
    refused({{"kind", "macro"}, {"name", "x"}, {"parameters", {{"rate", 1}}}}, ai::ToolErrorCode::InvalidArguments, "no parameter");
    refused({{"kind", "lfo"}, {"name", "x"}, {"settings", json::array()}}, ai::ToolErrorCode::InvalidArguments, "");
    // A knob that exists in another macro source is refused too: the knob is a parameter with one path.
    f.create("macro", "mood", json{{"knobs", json::array({json{{"name", "warmth"}}})}});
    const std::size_t afterMood = f.engine.sources().sources().size();
    const auto clash = f.call("signal.create_source",
                              json{{"kind", "macro"}, {"name", "other"},
                                   {"settings", {{"knobs", json::array({json{{"name", "warmth"}}})}}}});
    REQUIRE_FALSE(clash.success);
    CHECK(clash.error->code == ai::ToolErrorCode::Conflict);
    CHECK(f.engine.sources().sources().size() == afterMood);
}

TEST_CASE("signal.set_source changes what is named and nothing else, and refuses the rest", "[ai][tools][sources]") {
    Fixture f;
    f.create("lfo", "breath", json{{"shape", "saw"}}, json{{"rate", 2.0}, {"phase", 0.3}});
    const auto changed = f.call("signal.set_source", json{{"name", "breath"}, {"parameters", {{"rate", 0.5}}}});
    REQUIRE(changed.success);
    CHECK(baseOf(f.engine, "sources/breath/rate") == 0.5f);
    CHECK_THAT(static_cast<double>(baseOf(f.engine, "sources/breath/phase")), WithinAbs(0.3, 1e-6)); // untouched
    CHECK(changed.value.at("settings").at("shape") == "saw");                                     // untouched

    const auto shape = f.call("signal.set_source", json{{"name", "breath"}, {"settings", {{"shape", "square"}}}});
    REQUIRE(shape.success);
    CHECK(shape.value.at("settings").at("shape") == "square");
    CHECK(baseOf(f.engine, "sources/breath/rate") == 0.5f); // a setting change keeps the parameters

    const auto bad = [&](json args, ai::ToolErrorCode code) {
        const auto r = f.call("signal.set_source", std::move(args));
        INFO(r.summary);
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == code);
    };
    bad({{"name", "nobody"}, {"parameters", {{"rate", 1}}}}, ai::ToolErrorCode::NotFound);
    bad({{"name", "breath"}}, ai::ToolErrorCode::InvalidArguments);
    bad({{"name", "breath"}, {"parameters", {{"rate", 1000}}}}, ai::ToolErrorCode::OutOfRange);
    bad({{"name", "breath"}, {"parameters", {{"speed", 1}}}}, ai::ToolErrorCode::InvalidArguments);
    bad({{"name", "breath"}, {"settings", {{"seed", 1}}}}, ai::ToolErrorCode::InvalidArguments);
    CHECK(baseOf(f.engine, "sources/breath/rate") == 0.5f); // every refusal left it as it was
    // A refused value in settings leaves the settings as they were, and the parameters of the same call unwritten.
    const auto both = f.call("signal.set_source",
                             json{{"name", "breath"}, {"settings", {{"shape", "zigzag"}}}, {"parameters", {{"rate", 9.0}}}});
    REQUIRE_FALSE(both.success);
    CHECK(baseOf(f.engine, "sources/breath/rate") == 0.5f);
    CHECK(sourceNamed(f, "breath").at("settings").at("shape") == "square");

    // The sources the engine keeps for MIDI, the beat grid and the rest are not an agent's to change.
    f.engine.sources().add(signals::SourceRack::create("control", "pad"));
    f.engine.rebind();
    bad({{"name", "pad"}, {"parameters", {{"rate", 1}}}}, ai::ToolErrorCode::Unsupported);
    const auto removeControl = f.call("signal.remove_source", json{{"name", "pad"}});
    REQUIRE_FALSE(removeControl.success);
    CHECK(removeControl.error->code == ai::ToolErrorCode::Unsupported);
    CHECK(f.engine.sources().find("control", "pad") != nullptr);
}

TEST_CASE("A macro's knobs can be replaced, and the ones kept hold their values", "[ai][tools][sources]") {
    Fixture f;
    f.create("macro", "mood", json{{"knobs", json::array({json{{"name", "warmth"}}, json{{"name", "dread"}}})}});
    f.engine.params().find("macros/warmth")->setBaseComponent(0, 0.9f);
    const auto r = f.call("signal.set_source",
                          json{{"name", "mood"},
                               {"settings", {{"knobs", json::array({json{{"name", "warmth"}}, json{{"name", "calm"}}})}}}});
    REQUIRE(r.success);
    CHECK_THAT(static_cast<double>(baseOf(f.engine, "macros/warmth")), WithinAbs(0.9, 1e-6));
    CHECK(f.engine.params().find("macros/calm") != nullptr);
    CHECK(f.engine.params().find("macros/dread") == nullptr);
    CHECK(f.engine.signals().find("macro.calm").has_value());
}

TEST_CASE("signal.remove_source refuses while a route uses it, names the route, and can take the routes with it",
          "[ai][tools][sources]") {
    Fixture f;
    f.withFire();
    f.create("noise", "flicker");
    REQUIRE(f.route("noise.flicker", "lights/fire/intensity", 2.0).success);
    const std::size_t routes = f.engine.modulator().routes().size();

    const auto refused = f.call("signal.remove_source", json{{"name", "flicker"}});
    REQUIRE_FALSE(refused.success);
    CHECK(refused.error->code == ai::ToolErrorCode::Conflict);
    CHECK(refused.error->message.find("noise.flicker -> lights/fire/intensity") != std::string::npos);
    CHECK(refused.error->details.at("routes").at(0).at("target") == "lights/fire/intensity");
    CHECK(f.engine.sources().find("noise", "flicker") != nullptr);
    CHECK(f.engine.modulator().routes().size() == routes);

    const auto removed = f.call("signal.remove_source", json{{"name", "flicker"}, {"removeRoutes", true}});
    REQUIRE(removed.success);
    CHECK(removed.value.at("removedRoutes").size() == 1);
    CHECK(f.engine.sources().find("noise", "flicker") == nullptr);
    CHECK(f.engine.params().find("sources/flicker/rate") == nullptr);
    CHECK(f.engine.modulator().routes().size() == routes - 1);

    // A source nothing uses goes without the flag; an unknown name is refused.
    f.create("lfo", "idle");
    CHECK(f.call("signal.remove_source", json{{"name", "idle"}}).success);
    const auto unknown = f.call("signal.remove_source", json{{"name", "idle"}});
    REQUIRE_FALSE(unknown.success);
    CHECK(unknown.error->code == ai::ToolErrorCode::NotFound);
}

TEST_CASE("signal.remove_source also refuses while another source is triggered by it, and a route on its parameters",
          "[ai][tools][sources]") {
    Fixture f;
    f.create("timeline", "score", json{{"mode", "event"}});
    f.create("envelope", "hit", json{{"trigger", "timeline.score"}});
    const auto refused = f.call("signal.remove_source", json{{"name", "score"}, {"removeRoutes", true}});
    REQUIRE_FALSE(refused.success);
    CHECK(refused.error->code == ai::ToolErrorCode::Conflict);
    CHECK(refused.error->message.find("envelope source 'hit'") != std::string::npos);
    CHECK(f.engine.sources().find("timeline", "score") != nullptr);

    f.create("lfo", "slow");
    f.create("lfo", "fast");
    REQUIRE(f.route("lfo.slow", "sources/fast/rate", 1.0).success);
    const auto onParams = f.call("signal.remove_source", json{{"name", "fast"}});
    REQUIRE_FALSE(onParams.success);
    CHECK(onParams.error->message.find("lfo.slow -> sources/fast/rate") != std::string::npos);
}

TEST_CASE("One call is one undo step, and undo and redo put the rack and its routes back", "[ai][tools][sources][undo]") {
    Fixture f;
    f.withFire();
    ui::EditHistory history;
    const auto step = [&](const char* label, auto&& body) {
        app::EditCapture capture;
        capture.begin(f.engine);
        body();
        ui::EditCommand command = capture.finish(f.engine, label);
        REQUIRE_FALSE(command.empty());
        history.push(std::move(command));
    };

    step("Add a signal source", [&] { f.create("noise", "flicker", json{{"seed", 5}}, json{{"rate", 8.0}}); });
    CHECK(history.undoSize() == 1);
    CHECK(history.undoLabel() == "Add a signal source");
    step("Connect it", [&] { REQUIRE(f.route("noise.flicker", "lights/fire/intensity", 2.0).success); });
    const std::size_t routes = f.engine.modulator().routes().size();
    const json documentWith = app::sourcesDocument(f.engine);

    step("Remove a signal source", [&] {
        REQUIRE(f.call("signal.remove_source", json{{"name", "flicker"}, {"removeRoutes", true}}).success);
    });
    CHECK(editable(f) == 0);
    CHECK(f.engine.modulator().routes().size() == routes - 1);

    history.undo(f.engine); // the removal, with its route
    CHECK(app::sourcesDocument(f.engine) == documentWith);
    CHECK(f.engine.modulator().routes().size() == routes);
    CHECK(baseOf(f.engine, "sources/flicker/rate") == 8.0f);
    history.redo(f.engine);
    CHECK(editable(f) == 0);
    history.undo(f.engine);
    history.undo(f.engine); // the route
    history.undo(f.engine); // the source
    CHECK(editable(f) == 0);
    CHECK(f.engine.params().find("sources/flicker/rate") == nullptr);
    history.redo(f.engine);
    CHECK(f.engine.sources().find("noise", "flicker") != nullptr);
    CHECK(baseOf(f.engine, "sources/flicker/rate") == 8.0f);

    // A change is a step of its own and undoes to the value it had.
    step("Change a signal source", [&] {
        REQUIRE(f.call("signal.set_source", json{{"name", "flicker"}, {"parameters", {{"rate", 3.0}}}}).success);
    });
    CHECK(baseOf(f.engine, "sources/flicker/rate") == 3.0f);
    history.undo(f.engine);
    CHECK(baseOf(f.engine, "sources/flicker/rate") == 8.0f);
}

TEST_CASE("The tools carry the live-show and undo annotations of the route tools", "[ai][tools][sources]") {
    ai::ToolRegistry registry;
    ai::registerEngineTools(registry);
    for (const char* name : {"signal.create_source", "signal.set_source", "signal.remove_source"}) {
        const ai::Tool* tool = registry.find(name);
        REQUIRE(tool != nullptr);
        const ai::ToolAnnotations& a = tool->definition.annotations;
        INFO(name);
        CHECK(a.mutatesProject);
        CHECK(a.undoable);
        CHECK(a.liveShow == ai::LiveShow::Paused);
        CHECK(a.effectiveExecutionClass() == ai::ExecutionClass::Rebind);
        CHECK(tool->definition.since == 4);
    }
    CHECK(registry.find("signal.remove_source")->definition.annotations.destructive);
    // Each kind and each of its parameters is described, with its range, in the description an agent reads.
    const std::string& d = registry.find("signal.create_source")->definition.description;
    for (const char* word : {"lfo:", "noise:", "random:", "envelope:", "timeline:", "macro:", "rate (0.01 to 100, default 1)",
                             "smoothness (0 to 1, default 1)", "seed", "shape", "beatSync", "slewMs (0 to 5000",
                             "attackMs (0 to 60000", "sustain (0 to 1", "offset (-3600 to 3600", "trigger"}) {
        INFO(word);
        CHECK(d.find(word) != std::string::npos);
    }
}

TEST_CASE("Sources saved in a project come back with their settings, parameters and routes", "[ai][tools][sources][project]") {
    const auto path = testsupport::processTempDir() / "signal_sources_roundtrip.avgen.json";
    json before;
    {
        Fixture f;
        f.withFire();
        f.create("noise", "flicker", json{{"seed", 99}}, json{{"rate", 6.5}, {"smoothness", 0.4}});
        f.create("lfo", "breath", json{{"shape", "triangle"}}, json{{"rate", 0.2}, {"beatSync", true}});
        f.create("timeline", "score", json{{"mode", "event"}, {"keys", json::array({json{{"time", 2.0}, {"value", 1.0}}})}});
        REQUIRE(f.route("noise.flicker", "lights/fire/intensity", 1.5).success);
        before = app::sourcesDocument(f.engine);
        REQUIRE(f.engine.saveProject(path).has_value());
    }
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadProject(path).has_value());
    CHECK(app::sourcesDocument(engine) == before);
    std::size_t made = 0;
    for (const auto& source : engine.sources().sources()) {
        made += (source->name() == "flicker" || source->name() == "breath" || source->name() == "score") ? 1 : 0;
    }
    CHECK(made == 3);
    CHECK(baseOf(engine, "sources/flicker/rate") == 6.5f);
    bool routed = false;
    for (const params::ModRoute& r : engine.modulator().routes()) {
        routed = routed || (r.source == "noise.flicker" && r.target == "lights/fire/intensity");
    }
    CHECK(routed);
    // And the loaded rack answers the tools.
    ai::ToolRegistry registry;
    ai::registerEngineTools(registry);
    ai::ToolContext ctx(engine);
    const auto listed = registry.invoke("signal.list", json{{"query", "flicker"}}, ctx);
    REQUIRE(listed.success);
    REQUIRE(listed.value.at("sources").size() == 1);
    CHECK(listed.value.at("sources").at(0).at("settings").at("seed") == 99);
}

// ---- determinism ---------------------------------------------------------------------------------------------------

namespace {

// A campfire with a noise source routed to its light, the way an agent builds a flicker.
struct Fire {
    Fixture f;
    explicit Fire(const json& settings = json{{"seed", 12}}, const char* name = "flicker") {
        f.withFire();
        f.create("noise", name, settings, json{{"rate", 7.0}});
        REQUIRE(f.route(std::string("noise.") + name, "lights/fire/intensity", 2.0).success);
    }
    static constexpr double kRate = 60.0;
    void frame(long long k) {
        f.engine.update(FrameTime{static_cast<double>(k) / kRate, k == 0 ? 0.0 : 1.0 / kRate, static_cast<std::uint64_t>(k)});
    }
    void landing(long long k) { f.engine.update(FrameTime{static_cast<double>(k) / kRate, 0.0, 0}); }
    float intensity() { return f.engine.params().find("lights/fire/intensity")->finalComponent(0); }
};

} // namespace

TEST_CASE("A noise source routed to a light gives the same value on a seek as on the play", "[ai][tools][sources][seek]") {
    const std::vector<long long> frames{37, 121, 299, 480, 1013};
    std::vector<float> played;
    {
        Fire fire;
        long long k = 0;
        for (const long long frame : frames) {
            for (; k <= frame; ++k) {
                fire.frame(k);
            }
            played.push_back(fire.intensity());
        }
    }
    // The light flickers: the values differ from each other and from the light's own 4.
    bool varies = false;
    for (const float v : played) {
        varies = varies || v != played.front();
        CHECK(v != 4.0f);
    }
    CHECK(varies);
    for (std::size_t i = 0; i < frames.size(); ++i) {
        Fire fire;
        fire.f.engine.seekSeconds(static_cast<double>(frames[i]) / Fire::kRate);
        fire.landing(frames[i]);
        INFO("frame " << frames[i]);
        CHECK(fire.intensity() == played[i]);
        fire.frame(frames[i] + 1); // and the play carries on from the landing
        Fire straight;
        for (long long k = 0; k <= frames[i] + 1; ++k) {
            straight.frame(k);
        }
        CHECK(fire.intensity() == straight.intensity());
    }
}

TEST_CASE("Two runs with the same seed match, and another seed does not", "[ai][tools][sources][seek]") {
    const auto run = [](const json& settings, const char* name) {
        Fire fire(settings, name);
        std::vector<float> values;
        for (long long k = 0; k < 240; ++k) {
            fire.frame(k);
            values.push_back(fire.intensity());
        }
        return values;
    };
    CHECK(run(json{{"seed", 12}}, "flicker") == run(json{{"seed", 12}}, "flicker"));
    CHECK(run(json{{"seed", 12}}, "flicker") != run(json{{"seed", 13}}, "flicker"));
    // Unseeded, the seed comes from the name: the same name repeats, another name differs.
    CHECK(run(json::object(), "ember") == run(json::object(), "ember"));
    CHECK(run(json::object(), "ember") != run(json::object(), "spark"));
}
