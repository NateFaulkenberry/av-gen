// Every edit that says it can be undone is undone (ADR-3242).
//
// One real edit is made with every tool the catalogue calls undoable, and with document.patch on every top-level block of
// the scene and of the project, under Studio's edit history. Each must leave exactly one undo step; undo must put back the
// document and what the engine has made of it, and redo must bring the edit back. A tool or a block with no case here
// fails the first test, so a new one cannot be added without saying how it is undone.

#include "ai/transaction.hpp"
#include "analysis/analyzer.hpp"
#include "api/patch_guidance.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "assets/image.hpp"
#include "audio/audio_file.hpp"
#include "core/hash.hpp"
#include "core/time.hpp"
#include "scene/composition.hpp"
#include "support/gltf_fixture.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators_all.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <numbers>
#include <set>
#include <string>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

json xz(double x, double z) { return json::array({x, z}); }

json op(const char* what, const std::string& path, json value) {
    return json{{"op", what}, {"path", path}, {"value", std::move(value)}};
}
json patchOf(const char* document, json ops) { return json{{"document", document}, {"patch", std::move(ops)}}; }

// 24 s with two loud and two quiet parts and a click on every half second.
const fs::path& song() {
    static const fs::path file = [] {
        constexpr std::uint32_t rate = 48000;
        std::vector<float> mono(rate * 24);
        for (std::size_t i = 0; i < mono.size(); ++i) {
            const double t = static_cast<double>(i) / rate;
            const bool loud = t >= 8.0 && t < 16.0;
            double v = (loud ? 0.5 : 0.2) * std::sin(2.0 * std::numbers::pi * (loud ? 330.0 : 220.0) * t);
            v += (loud ? 0.3 : 0.02) * std::sin(2.0 * std::numbers::pi * 1760.0 * t);
            const double since = std::fmod(t, 0.5);
            if (since < 0.05) {
                v += 0.5 * (1.0 - since / 0.05) * std::sin(2.0 * std::numbers::pi * 2000.0 * t);
            }
            mono[i] = std::tanh(static_cast<float>(v) * 0.7f);
        }
        const fs::path out = testsupport::processTempDir() / "every_edit_song.wav";
        REQUIRE(audio::AudioFile::fromInterleaved(std::move(mono), 1, rate).writeWav(out).has_value());
        return out;
    }();
    return file;
}

// A saved project with something in it for every edit to act on, under Studio's history.
struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;

    explicit Rig(api::ClientKind kind) {
        static int serial = 0;
        root = fs::weakly_canonical(testsupport::processTempDir()) / fmt::format("every_edit_{}", ++serial);
        fs::remove_all(root);
        fs::create_directories(root);
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "test", "1"};
        o.permissions.readRoots = {root, song().parent_path(), fs::path(AVGEN_SOURCE_DIR) / "examples", fs::path(AVGEN_SOURCE_DIR) / "assets"};
        o.permissions.writeRoots = {root};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        build();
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

    json ok(const std::string& tool, const json& args = json::object()) {
        const auto r = s->call(tool, args);
        INFO(tool << " " << args.dump().substr(0, 400) << ": " << (r.error ? r.error->message + " | " + r.error->recovery : std::string("ok")));
        REQUIRE(r.success);
        if (r.job.has_value()) {
            const auto done = s->call("job.wait", json{{"id", *r.job}, {"timeoutMs", 120000}});
            INFO(done.result.dump().substr(0, 400));
            REQUIRE(done.success);
            REQUIRE(done.result.at("state") == "succeeded");
        }
        return r.result;
    }
    [[nodiscard]] fs::path folder() const { return root / "piece"; }

    void build() {
        ok("project.create", {{"path", "piece/"}, {"scene", "empty"}});
        std::vector<testsupport::GlbMesh> meshes(1);
        meshes[0].node = "Body";
        meshes[0].material = "Stone";
        testsupport::appendBox(meshes[0], {-0.5f, 0.0f, -0.5f}, {0.5f, 2.0f, 0.5f});
        const fs::path model = testsupport::writeMeshesGlb("every_edit_" + root.filename().string(), meshes);
        fs::copy_file(model, root / "box.glb", fs::copy_options::overwrite_existing);
        const json asset = ok("asset.import", {{"file", (root / "box.glb").string()}}).at("id");
        const auto body = [&](const char* name, json more) {
            json n{{"name", name}, {"kind", "gltf"}, {"asset", asset}};
            n.update(more);
            return n;
        };
        const json crowd{{"walls", json::array({{{"points", json::array({xz(0, -5), xz(0, -1)})}}})},
                         {"portals", json::array({{{"a", xz(0, -1)}, {"b", xz(0, 1)}}})},
                         {"groups", json::array({{{"name", "walkers"}, {"seed", 3}}, {{"name", "spare"}, {"seed", 4}}})},
                         {"schedule", json::array({{{"at", 1.0}, {"group", "walkers"}, {"command", "hold"}}})}};
        const json contacts{{"surfaces", json::array({{{"name", "glowmoss"}, {"match", {{"material", "moss"}}}}})},
                            {"rules", json::array({{{"name", "steps"}, {"when", {{"kind", "foot"}}}, {"do", json::array({{{"glow", json::object()}}})}}})}};
        ok("document.patch",
           patchOf("scene",
                   json::array({op("add", "/nodes",
                                   json::array({{{"name", "a"}, {"kind", "group"}}, body("b", json::object()),
                                                body("child", {{"parent", "b"}, {"position", {0.5, 1.0, 0.0}}}),
                                                body("m", {{"animation", {{"crowd", "walkers"}}}}),
                                                {{"name", "p"}, {"kind", "procedural"}, {"procedural", {{"source", {{"kind", "box"}}}}}}})),
                                op("add", "/lights", json::array({{{"name", "sun"}, {"type", "directional"}, {"direction", {-0.35, -0.88, -0.31}}, {"intensity", 2.0}}})),
                                op("add", "/heroes", json::array({{{"name", "b"}, {"position", {0.0, 0.0, 0.0}}, {"radius", 1.0}, {"height", 2.0}, {"importance", 0.9}}})),
                                op("add", "/crowd", crowd), op("add", "/contacts", contacts)})));
        ok("project.save");
    }
    void music() { ok("asset.import_audio", {{"file", song().string()}}); }

    void settle() {
        FrameTime t;
        t.renderTime = 0.5;
        t.deltaTime = 0.0;
        t.frameIndex = 15;
        engine.update(t);
    }
    // What a save would write, everything a snapshot keeps, and what the engine has made of them.
    json state() {
        settle();
        json out;
        out["project"] = engine.projectDocument(folder() / "piece.json");
        out["project"].erase("editor"); // how the panels are left open, which no undo changes
        json kept = ai::SnapshotStore::captureDocument(engine);
        out["scene"] = kept.value("composition", json());
        kept.erase("composition");
        out["values"] = std::move(kept);
        const scene::Scene& scene = engine.composition()->scene();
        out["live"] = {{"entities", scene.entities.size()}, {"lights", scene.lights.size()},
                       {"unboundTracks", engine.timeline().unboundTargets()}, {"heroes", engine.composition()->heroes().size()}};
        return out;
    }
};

using Do = std::function<void(Rig&)>;
struct Case {
    std::string tool;
    std::function<json(Rig&)> args;
    Do first = {};
    std::string block = {}; // document.patch: "scene/<key>" or "project/<key>"
    api::ClientKind as = api::ClientKind::Test;
};

std::function<json(Rig&)> just(json args) {
    return [args = std::move(args)](Rig&) { return args; };
}
Do call(std::string tool, json args = json::object()) {
    return [tool = std::move(tool), args = std::move(args)](Rig& r) { r.ok(tool, args); };
}
Do both(Do a, Do b) {
    return [a = std::move(a), b = std::move(b)](Rig& r) {
        a(r);
        b(r);
    };
}
void withMusic(Rig& r) { r.music(); }

// What a passed shader.check leaves behind; this host has no graphics card to run one.
json passedShader(Rig& r) {
    const fs::path staged = r.root / "staged" / "tint.wgsl";
    fs::create_directories(staged.parent_path());
    std::ofstream(staged, std::ios::binary) << "/*{\n\"INPUTS\": [{\"NAME\": \"amount\", \"TYPE\": \"float\", \"DEFAULT\": 0.5, \"MIN\": 0.0, \"MAX\": 1.0}]}*/\n"
                                               "fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {\n"
                                               "    return vec4<f32>(uv * inputs.amount, 0.0, 1.0);\n}\n";
    const std::string id = r.s->jobs().create("shader.check", "capture", json::object(), "");
    r.s->jobs().update(id, [&](api::JobRecord& j) {
        j.state = api::JobState::Succeeded;
        j.request["shader"] = json{{"name", "tint"}, {"stage", "post"}, {"source", staged.string()}, {"sha256", *sha256File(staged)}, {"inputs", json::object()}};
        j.result = json{{"shaderCheck", {{"passed", true}, {"summary", "ok"}, {"diagnostics", json::array()}}}};
    });
    return json{{"check", id}};
}
Do shader() {
    return [](Rig& r) { r.ok("shader.add", passedShader(r)); };
}

json logo(Rig& r) { // ADR-3410
    const std::vector<std::uint8_t> rgba(4 * 4 * 4, 200);
    fs::create_directories(r.folder() / "assets");
    REQUIRE(assets::writePng(r.folder() / "assets" / "logo.png", 4, 4, rgba).has_value());
    return json{{"name", "logo"}, {"file", "assets/logo.png"}};
}

json rock(Rig& r) {
    std::vector<std::uint8_t> rgba(4 * 4 * 4, 200);
    REQUIRE(assets::writePng(r.folder() / "assets" / "rock.png", 4, 4, rgba).has_value());
    return json{{"node", "b"}, {"material", "Stone"}, {"maps", {{"baseColor", "assets/rock.png"}}}};
}

const json kPond{{"name", "pond"}, {"look", "pond"}, {"ellipse", {{"center", {0.0, 0.0}}, {"size", {10.0, 8.0}}}}, {"level", 0.0}};
const json kSide{{"name", "side"}, {"position", {5.0, 2.0, 0.0}}, {"target", {0.0, 1.0, 0.0}}};
const json kKey{{"target", "nodes/a/position"}, {"time", 2.0}, {"value", {3.0, 0.0, 0.0}}};
const json kKey2{{"target", "nodes/a/position"}, {"time", 5.0}, {"value", {0.0, 0.0, 3.0}}};
const json kRoute{{"source", "audio.bass"}, {"target", "lights/sun/intensity"}, {"amount", 0.5}};
const json kLfo{{"kind", "lfo"}, {"name", "breath"}};
const json kGroup{{"name", "Pair"}, {"params", json::array({"nodes/a/position"})}};

const std::vector<Case>& cases() {
    static const std::vector<Case> all = [] {
        std::vector<Case> c;
        const auto add = [&](std::string tool, json args, Do first = {}) { c.push_back({std::move(tool), just(std::move(args)), std::move(first)}); };
        // The scene.
        add("scene.create_node", {{"name", "c"}, {"kind", "group"}, {"parent", "a"}});
        add("scene.delete_node", {{"name", "b"}});
        add("scene.set_parent", {{"name", "p"}, {"parent", "a"}});
        add("scene.set_node_transform", {{"name", "a"}, {"position", {1.0, 2.0, 3.0}}});
        add("scene.set_node_visible", {{"name", "a"}, {"visible", false}});
        add("parameter.set", {{"path", "nodes/a/position"}, {"value", {4.0, 5.0, 6.0}}});
        add("parameter.reset", {{"path", "nodes/a/position"}}, call("parameter.set", {{"path", "nodes/a/position"}, {"value", {4.0, 5.0, 6.0}}}));
        add("environment.set", {{"values", {{"scene/volumeDensity", 0.4}}}});
        add("field.create", {{"name", "bloom"}, {"radius", 6.0}});
        add("scene.create_water", kPond);
        add("scene.set_water", {{"name", "pond"}, {"look", "lake"}}, call("scene.create_water", kPond));
        c.push_back({"material.set_textures", rock});
        add("world.generate", {{"recipe", "glowmere-low"}});
        // Cameras.
        add("camera.set", {{"mode", "free"}, {"position", {1.0, 2.0, 9.0}}, {"target", {0.0, 1.0, 0.0}}});
        add("camera.add", kSide);
        add("camera.set_rig", {{"name", "side"}, {"position", {7.0, 2.0, 0.0}}}, call("camera.add", kSide));
        add("camera.remove", {{"name", "side"}}, call("camera.add", kSide));
        add("camera.set_path", {{"points", json::array({{{"position", {0.0, 2.0, 9.0}}}, {{"position", {0.0, 2.0, 3.0}}}})}, {"speed", 1.0}}, withMusic);
        add("camera.direct", json::object(), withMusic);
        add("camera.direct_disable", json::object(), both(withMusic, call("camera.direct")));
        add("camera.direct_resume", json::object(), both(withMusic, both(call("camera.direct"), call("camera.direct_disable"))));
        add("camera.direct_discard", json::object(), both(withMusic, call("camera.direct")));
        // How characters move, and what their feet do.
        add("nav.set_surface", {{"cellSize", 0.4}, {"bounds", 30.0}});
        add("nav.set_surface", {{"cellSize", 0.4}}, // nobody walks here yet
            call("document.patch", patchOf("scene", json::array({json{{"op", "remove"}, {"path", "/crowd"}}}))));
        add("nav.set_wall", {{"points", json::array({xz(5, 5), xz(8, 5)})}});
        add("nav.remove_wall", {{"index", 0}});
        add("nav.set_portal", {{"a", xz(3, -1)}, {"b", xz(3, 1)}});
        add("nav.remove_portal", {{"index", 0}});
        add("crowd.set_group", {{"name", "extras"}, {"radius", 0.25}, {"seed", 7}});
        add("crowd.remove_group", {{"name", "spare"}});
        add("crowd.assign_nodes", {{"group", "walkers"}, {"nodes", json::array({"b"})}});
        add("crowd.schedule", {{"entry", {{"at", 3.0}, {"group", "walkers"}, {"command", "hold"}}}});
        add("crowd.unschedule", {{"index", 0}});
        add("contact.set_rule", {{"name", "steps"}, {"do", json::array({{{"glow", {{"fade", 3.0}}}}})}});
        add("contact.set_surface", {{"name", "carpet"}, {"match", {{"material", "wool"}}}});
        add("contact.set_override", {{"rule", "steps"}, {"from", 4.0}, {"to", 8.0}, {"enabled", false}});
        add("contact.set_tier", {{"budgets", {{"glow", {{"featured", 1}}}}}});
        add("contact.set_sound", {{"on", false}, {"level", -9.0}});
        // The piece.
        add("sequence.add_marker", {{"time", 4.0}, {"name", "VERSE"}});
        add("sequence.add_shot", {{"name", "Establish"}, {"start", 0.0}, {"duration", 12.0}});
        add("sequence.add_overlay", {{"text", "HELLO"}, {"start", 4.0}, {"end", 8.0}});
        add("sequencer.add_keyframe", kKey);
        {
            json looped = kKey;
            looped["loopLength"] = 8.0;
            add("sequencer.add_keyframe", looped);
            add("sequencer.add_keyframe", looped, call("sequencer.add_keyframe", kKey)); // on a track already there
        }
        add("sequencer.remove_track", {{"target", "nodes/a/position"}}, call("sequencer.add_keyframe", kKey));
        add("sequencer.move_key", {{"target", "nodes/a/position"}, {"time", 2.0}, {"newTime", 3.0}}, call("sequencer.add_keyframe", kKey));
        add("sequencer.delete_key", {{"target", "nodes/a/position"}, {"time", 2.0}}, both(call("sequencer.add_keyframe", kKey), call("sequencer.add_keyframe", kKey2)));
        add("timeline.create_group", kGroup, call("sequencer.add_keyframe", kKey));
        const Do grouped = both(call("sequencer.add_keyframe", kKey), call("timeline.create_group", kGroup));
        add("timeline.move", {{"params", json::array({"nodes/a/position"})}, {"to", ""}}, grouped);
        add("timeline.rename_group", {{"group", "Pair"}, {"name", "Trio"}}, grouped);
        add("timeline.color_group", {{"group", "Pair"}, {"color", "#123456"}}, grouped);
        add("timeline.delete_group", {{"group", "Pair"}}, grouped);
        add("timeline.organise", {{"auto", true}, {"params", json::array({"nodes/a/position"})}}, call("sequencer.add_keyframe", kKey));
        // Live mode, MIDI mappings and control channels (ADR-3320).
        add("project.set_live_mode", {{"live", true}});
        add("project.set_live_mode", {{"live", false}}, call("project.set_live_mode", {{"live", true}}));
        const json knob{{"number", 1}, {"parameter", "lights/sun/intensity"}};
        const auto mapped = [](Rig& r) { return r.ok("midi.list_mappings").at("mappings").at(0).at("id"); };
        add("midi.add_mapping", knob);
        c.push_back({"midi.set_mapping", [mapped](Rig& r) { return json{{"id", mapped(r)}, {"max", 3.0}}; },
                     call("midi.add_mapping", knob)});
        c.push_back({"midi.remove_mapping", [mapped](Rig& r) { return json{{"id", mapped(r)}}; },
                     call("midi.add_mapping", knob)});
        add("midi.add_key_mappings", {{"from", 60}, {"to", 62}, {"control", "key_{note}"}});
        add("modulation.create_many", {{"routes", json::array({kRoute, kRoute})}});
        add("midi.set_channel", {{"name", "intensity"}, {"rest", 0.5}});
        add("midi.remove_channel", {{"name", "intensity"}}, call("midi.set_channel", {{"name", "intensity"}}));
        // ADR-3398: colours that follow the chord.
        const json chordLight{{"bind", json::array({{{"color", "root"}, {"target", "lights/sun/color"}}})}};
        add("harmony.set", chordLight);
        add("harmony.set", {{"wheel", 1}, {"wheels", json::array({{{"builtIn", "cool"}}, {{"builtIn", "warm"}}})}}, call("harmony.set", chordLight));
        add("harmony.set", {{"unbind", json::array({"lights/sun/color"})}}, call("harmony.set", chordLight));
        add("harmony.remove", json::object(), call("harmony.set", chordLight));
        // Sound, and what follows it.
        add("asset.import_audio", {{"file", song().string()}});
        add("audio.import_stem", {{"file", song().string()}, {"key", "drums"}}, withMusic);
        const Do stem = both(withMusic, call("audio.import_stem", {{"file", song().string()}, {"key", "drums"}}));
        add("audio.remove_stem", {{"key", "drums"}}, stem);
        add("audio.set_feeds", {{"beat", "drums"}}, both(withMusic, call("audio.import_stem", {{"file", song().string()}, {"key", "drums"}, {"role", "drums"}})));
        add("audio.apply_sections", json::object(), both(withMusic, call("audio.analyze_song")));
        add("audio.use_analysis", json::object(), both(withMusic, call("audio.analyze_song")));
        add("modulation.create", kRoute);
        const Do routed = call("modulation.create", kRoute);
        const auto last = [](json more) {
            return [more](Rig& r) {
                json args{{"index", r.engine.modulator().routes().size() - 1}};
                args.update(more);
                return args;
            };
        };
        c.push_back({"modulation.set_depth", last({{"amount", 0.25}}), routed});
        c.push_back({"modulation.set_route", last({{"op", "multiply"}}), routed});
        {
            json followed = kRoute;
            followed["depthSource"] = "audio.bass";
            followed["depthMin"] = 0.2;
            add("modulation.create", followed);
            c.push_back({"modulation.set_route", last({{"depthSource", "audio.bass"}, {"depthMax", 0.5}}), routed});
            c.push_back({"modulation.set_route", last({{"depthSource", ""}}), call("modulation.create", followed)});
        }
        c.push_back({"modulation.remove", last(json::object()), routed});
        add("signal.create_source", kLfo);
        add("signal.set_source", {{"name", "breath"}, {"settings", {{"shape", "square"}}}}, call("signal.create_source", kLfo));
        add("signal.remove_source", {{"name", "breath"}}, call("signal.create_source", kLfo));
        // The rest of the project.
        c.push_back({"shader.add", passedShader});
        add("shader.set", {{"name", "tint"}, {"enabled", false}}, shader());
        add("shader.remove", {{"name", "tint"}}, shader());
        {
            const json looks{{"name", "main"},
                             {"slots", {{{"name", "sun"}, {"kind", "range"}, {"parameter", "lights/sun/intensity"}, {"min", 0.5}, {"max", 2.0}}}},
                             {"every", 10.0}};
            add("look_picker.set", looks);
            const json words{{"name", "title"}, {"text", "NIGHT"}};
            add("overlay.text", words);
            c.push_back({"overlay.text", just({{"name", "title"}, {"text", "DAY"}}), call("overlay.text", words)});
            c.push_back({"overlay.picture", logo});
            add("overlay.shape", {{"name", "frame"}, {"shape", "rectangle"}});
            c.push_back({"overlay.remove", just({{"name", "title"}}), call("overlay.text", words)});
            c.push_back({"look_picker.set", just({{"name", "main"}, {"transition", 9.0}}), call("look_picker.set", looks)});
            c.push_back({"look_picker.save_favourite", just({{"favourite", "dusk"}}), call("look_picker.set", looks)});
            c.push_back({"look_picker.remove", just({{"name", "main"}}), call("look_picker.set", looks)});
        }
        add("project.set_creative_direction", {{"world", "A cold shore"}});
        c.push_back({"project.write_creative_direction", just({{"field", "mood"}, {"text", "quiet"}}), {}, {}, api::ClientKind::Studio});
        c.push_back({"project.restore_snapshot", [](Rig& r) {
                         const json id = r.ok("project.create_snapshot", {{"label", "before"}}).at("id");
                         r.ok("scene.delete_node", {{"name", "p"}});
                         r.ok("parameter.set", {{"path", "nodes/a/position"}, {"value", {4.0, 5.0, 6.0}}});
                         return json{{"id", id}};
                     }});
        add("project.localize_assets", json::object(), [](Rig& r) { REQUIRE(r.engine.loadAudio(song()).has_value()); });
        c.push_back({"project.apply_fix", [](Rig& r) {
                         // A stem named where it is not, in a project that has since been given a file of that name.
                         audio::StemSource stem;
                         stem.key = "kick";
                         stem.label = "Kick";
                         stem.file = r.folder() / "old-place" / "kick.wav";
                         r.engine.setStems({stem});
                         r.ok("project.save");
                         r.ok("project.open", {{"path", (r.folder() / "piece.json").string()}, {"ifDirty", "discard"}});
                         r.edits.clearHistory(); // as Studio does with every open
                         fs::create_directories(r.folder() / "audio");
                         fs::copy_file(song(), r.folder() / "audio" / "kick.wav");
                         json ids = json::array();
                         for (const json& f : r.ok("project.list_fixes").at("fixes")) {
                             ids.push_back(f.at("id"));
                         }
                         REQUIRE_FALSE(ids.empty());
                         return json{{"ids", ids}};
                     }});

        // document.patch, a block at a time.
        const auto patch = [&](const char* document, const std::string& key, json ops, Do first = {}) {
            c.push_back({"document.patch", just(patchOf(document, std::move(ops))), std::move(first), std::string(document) + "/" + key});
        };
        const auto scene = [&](const std::string& key, json value) { patch("scene", key, json::array({op("add", "/" + key, std::move(value))})); };
        scene("name", "another");
        scene("camera", {{"mode", 1}, {"position", {0.0, 2.0, 7.0}}, {"target", {0.0, 1.0, 0.0}}, {"fov", 35.0}});
        scene("cameraDirection", {{"cameras", json::array({{{"id", 1}, {"name", "Main"}, {"autoDirector", false}},
                                                           {{"id", 2}, {"name", "wide"}, {"slug", "wide"}, {"placement", "free"}, {"position", {0.0, 9.0, 9.0}}, {"target", {0.0, 0.0, 0.0}}, {"fov", 50.0}, {"autoDirector", false}}})}});
        scene("lightRig", {{"name", "two"}, {"lights", json::array({{{"name", "key"}, {"type", "directional"}, {"intensity", 2.0}}})}});
        scene("lights", json::array({{{"name", "lamp"}, {"type", "point"}, {"position", {0.0, 3.0, 0.0}}, {"intensity", 5.0}}}));
        scene("navBodyRadius", 0.7);
        scene("navCellSize", 0.5);
        scene("navWadeDepth", 1.1);
        scene("wind", {{"speed", 3.0}});
        scene("post", {{"bloomIntensity", 0.05}});
        scene("environment", {{"background", {1.0, 0.0, 0.0}}});
        scene("composition", {{"focalPoints", json::array({{{"name", "centre"}, {"position", {0.0, 2.2, 0.0}}, {"radius", 4.0}}})}});
        scene("heroes", json::array({{{"name", "a"}, {"position", {1.0, 0.0, 0.0}}, {"radius", 1.0}, {"height", 3.0}, {"importance", 0.2}}}));
        scene("effects", json::array({{{"id", "aurora"}, {"type", "aurora"}, {"name", "Aurora"}, {"owner", {{"kind", "world"}}}, {"enabled", true}, {"order", 0}}}));
        scene("entityProfiles", (fs::path(AVGEN_SOURCE_DIR) / "examples" / "entities" / "crowd.profiles.json").string());
        scene("entities", json::array({{{"name", "walker"}, {"node", "b"}, {"seed", 7}}}));
        scene("fields", json::array({{{"name", "bloom"}, {"radius", 6.0}}}));
        scene("staging", {{"actors", json::array({{{"name", "lead"}, {"body", "b"}}})}, {"scenarios", json::array()}});
        scene("graph", {{"format", "avgen-graph"}, {"version", 1}, {"name", "none"}, {"nodes", json::array()}});
        scene("grids", json::array({{{"name", "bake"}, {"resolution", {8, 8, 8}}, {"boundsMin", {-1.0, -1.0, -1.0}}, {"boundsMax", {1.0, 1.0, 1.0}}}}));
        scene("materialPrograms", json::array({(fs::path(AVGEN_SOURCE_DIR) / "examples" / "materials" / "brushed-metal.material.json").string()}));
        patch("scene", "nodes", json::array({op("add", "/nodes/-", {{"name", "late"}, {"kind", "group"}}), json{{"op", "remove"}, {"path", "/nodes/4"}}}));
        scene("worldEvents", json::array({{{"name", "bark"}, {"radius", 80.0}, {"magnitude", 1.0}}}));
        patch("scene", "ecosystem",
              json::array({op("add", "/ecosystem", {{"maxSprites", 5000}, {"layers", json::array({{{"name", "motes"}, {"hosts", "p"}, {"template", "motes.json"}}})}})}),
              [](Rig& r) { std::ofstream(r.folder() / "motes.json") << R"({"points": [[0, 1, 0, 0.5, 0.5, 0.1]]})"; });
        scene("astral", {{"particles", 65536}, {"grid", 64}});
        scene("clouds", {{"lobes", json::array({{{"c", {-6.0, 8.0, -12.0}}, {"r", 7.0}, {"density", 1.0}}})}});
        scene("attractorWorld", {{"seed", 9}, {"resolution", 256}, {"extent", 2000}});
        scene("flight", {{"route", json::array({{{"position", {0.0, 0.0}}, {"altitude", 5.0}}, {{"position", {0.0, 40.0}}, {"altitude", 5.0}}})}});
        scene("meshWire", {{"targets", json::array({"b"})}, {"intensity", 1.0}});
        scene("corruption", {{"targets", json::array({"b"})}, {"amount", 1.0}});
        scene("lunarWorld", {{"seed", 3}, {"extent", 200}, {"spacing", 10}});
        const Do other = [](Rig& r) { std::ofstream(r.folder() / "other.scene.json") << R"({"format": "avgen-scene", "version": 1, "nodes": []})"; };
        const json leg{{"world", "other.scene.json"}, {"exit", {0.0, 8.0, 10.0}}, {"flight", json::array({{0, 5, 14, 3.0}, {0, 5, 4, 5.0}})}};
        patch("scene", "portal", json::array({op("add", "/portal", leg)}), other);
        patch("scene", "portals", json::array({op("add", "/portal", leg), op("add", "/portals", json::array({leg}))}), other);
        scene("looks", json::array({{{"name", "dusk"}, {"from", 1}, {"params", {{"scene/volumeDensity", 0.2}}}}}));
        scene("crowd", {{"groups", json::array({{{"name", "walkers"}, {"seed", 9}}})}});
        scene("contacts", {{"rules", json::array({{{"name", "drips"}, {"when", {{"kind", "foot"}}}, {"do", json::array({{{"ripple", json::object()}}})}}})}});

        const auto project = [&](const std::string& key, const std::string& path, json value, Do first = {}) {
            patch("project", key, json::array({op("add", path, std::move(value))}), std::move(first));
        };
        project("live", "/live/priority", json::array({"shadows"}));
        project("feeds", "/feeds/beat", "stem.drums", stem);
        project("assets.stems", "/assets/stems", json::array({{{"key", "kick"}, {"file", "audio/every_edit_song.wav"}}}), withMusic);
        patch("project", "assets.audio", json::array({json{{"op", "remove"}, {"path", "/assets/audio"}}}), withMusic);
        project("transport", "/transport/tempo", {{"bpm", 123.0}, {"source", "user"}});
        project("render", "/render/width", 640);
        project("pathtrace", "/pathtrace/samples", 77);
        project("cameraShotSpans", "/cameraShotSpans", json::array(), both(withMusic, call("camera.direct")));
        project("parkedDirector", "/parkedDirector", json(), both(withMusic, both(call("camera.direct"), call("camera.direct_disable"))));
        project("autoDirector", "/autoDirector/maxShot", 9.0);
        project("effects", "/effects", json::array({{{"id", "aurora"}, {"type", "aurora"}, {"name", "Aurora"}, {"owner", {{"kind", "world"}}}, {"enabled", true}, {"order", 0}}}));
        project("sources", "/sources/-", {{"kind", "lfo"}, {"name", "slow"}});
        project("sequence", "/sequence/markers", json::array({{{"time", 4.0}, {"name", "A"}}}), call("sequence.add_marker", {{"time", 1.0}, {"name", "B"}}));
        project("timelineGroups", "/timelineGroups", json(), grouped);
        return c;
    }();
    return all;
}

std::string nameOf(const Case& c) { return c.block.empty() ? c.tool : c.tool + " " + c.block; }

std::string differences(const json& want, const json& got, std::size_t most = 4) {
    std::string out;
    std::size_t n = 0;
    for (const json& d : json::diff(want, got)) {
        if (++n <= most) {
            out += (out.empty() ? "" : "; ") + d.dump().substr(0, 150);
        }
    }
    return n > most ? out + fmt::format("; and {} more", n - most) : out;
}

std::string said(const ui::EditApply& applied) {
    std::string out;
    for (const std::string& problem : applied.problems) {
        out += (out.empty() ? "" : " | ") + problem;
    }
    return out;
}

// Blocks a patch cannot change, or that are written and not chosen.
const std::map<std::string, std::string>& notEdited() {
    static const std::map<std::string, std::string> all = {{"scene/format", "says what kind of file it is"},
                                                           {"scene/version", "says what kind of file it is"}};
    return all;
}

} // namespace

TEST_CASE("every tool that says it can be undone, and every block a patch can change, has an undo tested here", "[api][undo][adr3242]") {
    Rig rig(api::ClientKind::Test);
    std::set<std::string> have;
    for (const Case& c : cases()) {
        have.insert(c.tool);
        if (!c.block.empty()) {
            have.insert(c.block);
        }
    }
    for (const ai::Tool* tool : rig.s->tools().all()) {
        if (tool->definition.annotations.undoable) {
            INFO(tool->definition.name << " says it can be undone: add an edit with it to cases()");
            CHECK(have.contains(tool->definition.name));
        }
    }
    const auto block = [&](const std::string& name) {
        INFO("document.patch can change " << name << ": add an edit of it to cases()");
        CHECK(have.contains(name) != notEdited().contains(name));
    };
    for (const std::string_view key : scene::sceneFileKeys()) {
        block("scene/" + std::string(key));
    }
    for (const std::string_view key : app::Engine::patchableProjectBlocks()) {
        block("project/" + std::string(key));
    }
}

TEST_CASE("one undo takes an edit back, whatever made it, and redo makes it again", "[api][undo][adr3242]") {
    const char* only = std::getenv("AVGEN_UNDO_CASE");
    for (const Case& c : cases()) {
        if (only != nullptr && nameOf(c).find(only) == std::string::npos) {
            continue;
        }
        DYNAMIC_SECTION(nameOf(c) << " #" << (&c - cases().data())) { // two of one name are one section to Catch2
            Rig rig(c.as);
            if (c.first) {
                c.first(rig);
            }
            const json args = c.args(rig);
            const json before = rig.state();
            const std::size_t steps = rig.edits.history().undoSize();
            rig.ok(c.tool, args);
            const json after = rig.state();
            INFO("the edit: " << differences(before, after));
            REQUIRE(after != before);
            std::string made;
            for (const std::string& label : rig.edits.history().labels()) {
                made += label + " / ";
            }
            INFO("the history: " << made);
            CHECK(rig.edits.history().undoSize() == steps + 1);
            if (rig.edits.history().undoSize() > steps) {
                CHECK(said(rig.edits.history().undo(rig.engine)) == "");
                CHECK(differences(before, rig.state()) == "");
                CHECK(said(rig.edits.history().redo(rig.engine)) == "");
                CHECK(differences(after, rig.state()) == "");
                CHECK(said(rig.edits.history().undo(rig.engine)) == "");
                CHECK(differences(before, rig.state()) == "");
            }
        }
    }
}

namespace {

// Everything in the scene that goes by the name of node b, or hangs off it.
void pointAtB(Rig& r) {
    r.ok("sequencer.add_keyframe", {{"target", "nodes/b/position"}, {"time", 2.0}, {"value", {3.0, 0.0, 0.0}}});
    r.ok("sequencer.add_keyframe", {{"target", "nodes/child/position"}, {"time", 2.0}, {"value", {0.0, 3.0, 0.0}}});
    r.ok("timeline.create_group", {{"name", "Pair"}, {"params", json::array({"nodes/b/position", "nodes/child/position"})}});
    r.ok("signal.create_source", kLfo);
    r.ok("modulation.create", {{"source", "lfo.breath"}, {"target", "nodes/child/scale"}, {"amount", 0.5}, {"chain", {{"attackMs", 400.0}, {"decayMs", 400.0}}}});
    r.ok("modulation.create", {{"source", "lfo.breath"}, {"target", "nodes/p/scale"}, {"amount", 0.5}, {"chain", {{"attackMs", 400.0}, {"decayMs", 400.0}}}});
    r.ok("contact.set_rule", {{"name", "touched"}, {"when", {{"kind", "foot"}, {"entity", "walker"}}}, {"do", json::array({{{"glow", json::object()}}})}});
    r.ok("document.patch",
         patchOf("scene", json::array({op("add", "/entities", json::array({{{"name", "walker"}, {"node", "b"}, {"seed", 7}}})),
                                       op("add", "/lights/-", {{"name", "lamp"}, {"type", "point"}, {"node", "b"}, {"position", {0.0, 3.0, 0.0}}, {"intensity", 5.0}}),
                                       op("add", "/cameraDirection", {{"cameras", json::array({{{"id", 1}, {"name", "Main"}, {"autoDirector", false}},
                                                                                              {{"id", 2}, {"name", "chase"}, {"slug", "chase"}, {"placement", "free"}, {"followNode", "b"}, {"position", {0.0, 9.0, 9.0}}, {"target", {0.0, 0.0, 0.0}}, {"fov", 50.0}, {"autoDirector", false}}})}})})));
    r.ok("parameter.set", {{"path", "nodes/child/scale"}, {"value", {2.0, 2.0, 2.0}}});
    r.ok("parameter.set", {{"path", "nodes/b/roughnessScale"}, {"value", 0.25}});
}

// What a person has in front of them, which is no part of an edit.
json around(Rig& r) {
    const scene::Composition& comp = *r.engine.composition();
    const scene::CameraPose eye = comp.editorCamera();
    json out{{"playhead", r.engine.transport().positionSeconds()}, {"playing", r.engine.isPlaying()},
             {"eye", {eye.position.x, eye.position.y, eye.position.z, eye.target.x, eye.target.y, eye.target.z}},
             {"view", {static_cast<int>(comp.viewportView().mode), comp.viewportView().camera}}, {"folded", r.engine.timelineCollapsed()}, {"signals", json::object()}};
    for (const params::ModRoute& route : r.engine.modulator().routes()) {
        if (route.target == "nodes/p/scale") {
            out["signals"][route.target] = {route.lastOutput, route.targetParam != nullptr};
        }
    }
    return out;
}

} // namespace

TEST_CASE("Two edits undone and redone pass through every stage they were made in", "[api][undo][adr3242]") {
    const std::vector<std::pair<std::string, json>> edits = {
        {"scene.delete_node", {{"name", "b"}}},
        {"nav.remove_wall", {{"index", 0}}},
        {"field.create", {{"name", "bloom"}, {"radius", 6.0}, {"source", "b"}}},
        {"document.patch", patchOf("scene", json::array({op("add", "/environment/background", {1.0, 0.0, 0.0})}))},
        {"document.patch", patchOf("scene", json::array({op("add", "/nodes/1/tags", {"hero"}), op("add", "/navCellSize", 0.5)}))},
        {"world.generate", {{"recipe", "glowmere-low"}}},
    };
    for (const auto& [tool, args] : edits) {
        DYNAMIC_SECTION(tool << " " << args.dump().substr(0, 60)) {
            Rig rig(api::ClientKind::Test);
            rig.music();
            pointAtB(rig);
            for (int i = 0; i <= 30; ++i) {
                FrameTime t;
                t.renderTime = i / 30.0;
                t.deltaTime = i == 0 ? 0.0 : 1.0 / 30.0;
                t.frameIndex = static_cast<std::uint64_t>(i);
                rig.engine.transport().seek(t.renderTime);
                rig.engine.update(t);
            }
            scene::CameraPose eye;
            eye.position = {4.0f, 5.0f, 6.0f};
            eye.target = {1.0f, 1.0f, 1.0f};
            rig.engine.composition()->setEditorCamera(eye);
            const json seen = around(rig);
            REQUIRE(seen.at("signals").at("nodes/p/scale").at(0) != 0.0f);
            const auto document = [&] { // without a frame, which would move the running signals on
                json out = ai::SnapshotStore::captureDocument(rig.engine);
                out["project"] = rig.engine.projectDocument(rig.folder() / "piece.json");
                out["project"].erase("editor");
                return out;
            };

            std::vector<json> stage{document()};
            rig.ok(tool, args);
            stage.push_back(document());
            rig.edits.history().beginDrag(rig.engine, "Move a", {"nodes/a/position"}, {"a"});
            REQUIRE(ui::setBaseComponents(rig.engine, "nodes/a/position", {7.0f, 0.0f, 7.0f}));
            rig.edits.history().commitDrag(rig.engine);
            stage.push_back(document());
            const bool kept = tool != "document.patch"; // a patch starts the signals again itself
            const json then = around(rig);
            if (kept) {
                CHECK(differences(seen, then) == "");
            }

            CHECK(said(rig.edits.history().undo(rig.engine)) == "");
            CHECK(differences(stage[1], document()) == "");
            CHECK(said(rig.edits.history().undo(rig.engine)) == "");
            CHECK(differences(stage[0], document()) == "");
            CHECK(differences(then, around(rig)) == "");
            CHECK(rig.engine.timeline().unboundTargets().empty());
            CHECK(rig.engine.composition()->entityWorld().binding("b")->exists);
            CHECK(said(rig.edits.history().redo(rig.engine)) == "");
            CHECK(differences(stage[1], document()) == "");
            CHECK(said(rig.edits.history().redo(rig.engine)) == "");
            CHECK(differences(stage[2], document()) == "");
            CHECK(differences(then, around(rig)) == "");
        }
    }
}

TEST_CASE("Characters stand where a scrub puts them after an undo that reads the scene again", "[api][undo][adr3242]") {
    Rig rig(api::ClientKind::Test);
    rig.music();
    rig.ok("document.patch",
           patchOf("scene", json::array({op("add", "/entities", json::array({{{"name", "walker"}, {"node", "b"}, {"seed", 7},
                                                                              {"behaviors", json::array({{{"kind", "wander"}, {"speed", 2.0}, {"radius", 12.0}}})}}}))})));
    const auto frameAt = [&](double seconds) {
        FrameTime t;
        t.renderTime = seconds;
        t.deltaTime = 0.0;
        rig.engine.update(t);
    };
    const auto stands = [&] {
        const scene::Composition& comp = *rig.engine.composition();
        return comp.nodeWorldTransform(*comp.findNode("b")).position;
    };
    frameAt(0.0);
    const glm::vec3 start = stands();
    rig.engine.seekSeconds(4.0);
    frameAt(4.0);
    const glm::vec3 there = stands();
    REQUIRE(glm::distance(start, there) > 0.5f);

    const auto [key, value] = GENERATE(table<std::string, json>({{"/wind", {{"speed", 3.0}}}, {"/navCellSize", 0.5}}));
    INFO(key);
    rig.ok("document.patch", patchOf("scene", json::array({op("add", key, value)})));
    frameAt(4.0);
    CHECK(glm::distance(stands(), there) < 1e-4f);
    REQUIRE(rig.edits.history().undo(rig.engine).ok());
    CHECK(rig.engine.transport().positionSeconds() == 4.0);
    frameAt(4.0);
    CHECK(glm::distance(stands(), there) < 1e-4f);
    REQUIRE(rig.edits.history().redo(rig.engine).ok());
    frameAt(4.0);
    CHECK(glm::distance(stands(), there) < 1e-4f);
}

TEST_CASE("Characters stand where a scrub puts them after an edit is refused and rolled back", "[api][undo][adr3242]") {
    Rig rig(api::ClientKind::Test);
    rig.music();
    rig.ok("document.patch",
           patchOf("scene", json::array({op("add", "/entities", json::array({{{"name", "walker"}, {"node", "b"}, {"seed", 7},
                                                                              {"behaviors", json::array({{{"kind", "wander"}, {"speed", 2.0}, {"radius", 12.0}}})}}}))})));
    const auto frameAt = [&](double seconds) {
        FrameTime t;
        t.renderTime = seconds;
        t.deltaTime = 0.0;
        rig.engine.update(t);
    };
    const auto stands = [&] {
        const scene::Composition& comp = *rig.engine.composition();
        return comp.nodeWorldTransform(*comp.findNode("b")).position;
    };
    frameAt(0.0);
    const glm::vec3 start = stands();
    rig.engine.seekSeconds(4.0);
    frameAt(4.0);
    const glm::vec3 there = stands();
    REQUIRE(glm::distance(start, there) > 0.5f);
    const json before = ai::SnapshotStore::captureDocument(rig.engine);

    SECTION("a refused transaction") {
        const std::string id = rig.ok("transaction.begin", {{"label", "Add a lamp"}}).at("id").get<std::string>();
        api::CallOptions in;
        in.transaction = id;
        REQUIRE(rig.s->call("scene.create_node", {{"kind", "group"}, {"name", "lamp"}}, in).success);
        REQUIRE(rig.engine.composition()->findNode("lamp") != nullptr);
        REQUIRE(rig.s->call("transaction.rollback", {{"id", id}}).success);
        CHECK(rig.engine.composition()->findNode("lamp") == nullptr);
    }
    SECTION("a point kept earlier") {
        REQUIRE(ai::SnapshotStore::applyDocument(rig.engine, before).has_value());
    }
    CHECK(rig.engine.transport().positionSeconds() == 4.0);
    frameAt(4.0);
    CHECK(glm::distance(stands(), there) < 1e-4f);
    CHECK(differences(before, ai::SnapshotStore::captureDocument(rig.engine)) == "");
}

TEST_CASE("A background colour is changed, undone and redone in the scene that stands", "[api][undo][adr3242]") {
    Rig rig(api::ClientKind::Test);
    const scene::Composition* const standing = rig.engine.composition();
    const glm::vec3 was = rig.engine.scene().environment.backgroundColor;
    rig.ok("document.patch", patchOf("scene", json::array({op("add", "/environment/background", {1.0, 0.25, 0.0})})));
    CHECK(rig.engine.scene().environment.backgroundColor == glm::vec3(1.0f, 0.25f, 0.0f));
    REQUIRE(rig.edits.history().undo(rig.engine).ok());
    CHECK(rig.engine.scene().environment.backgroundColor == was);
    REQUIRE(rig.edits.history().redo(rig.engine).ok());
    CHECK(rig.engine.scene().environment.backgroundColor == glm::vec3(1.0f, 0.25f, 0.0f));
    CHECK(rig.engine.composition() == standing);
}

// Checking the blocks that differ comes to what checking everything does (ADR-3245), the same words included.
TEST_CASE("A patched scene is judged by its changed blocks as it would be by all of them", "[api][undo][adr3245]") {
    const auto same = [](const std::string& what, const json& before, const json& patched) {
        INFO(what);
        const json whole = api::newSceneFindingsJson(before, patched, true);
        CHECK(api::newSceneFindingsJson(before, patched, false).dump() == whole.dump());
        return !whole.empty();
    };
    std::size_t judged = 0;
    std::size_t refused = 0;
    const auto judge = [&](const std::string& what, const json& before, const json& patched) {
        ++judged;
        refused += same(what, before, patched) ? 1 : 0;
    };
    for (const Case& c : cases()) {
        if (c.block.rfind("scene/", 0) != 0) {
            continue;
        }
        Rig rig(c.as);
        pointAtB(rig);
        if (c.first) {
            c.first(rig);
        }
        const json before = rig.engine.composition()->toJson();
        const json patched = before.patch(c.args(rig).at("patch"));
        judge(nameOf(c), before, patched);
        const std::string key = c.block.substr(6);
        // The edited block broken, alone and beside a block that was broken before.
        for (const json& wrong : {json("nonsense"), json(-1), json(true), json(nullptr), json::array({json::object(), 3}), json{{"notAKey", 1}}}) {
            json broken = patched;
            broken[key] = wrong;
            judge(nameOf(c) + " = " + wrong.dump(), before, broken);
            json already = before;
            already["wind"] = {{"speed", "fast"}, {"notAKey", 1}};
            broken["wind"] = already["wind"];
            judge(nameOf(c) + " = " + wrong.dump() + ", in a scene that was broken", already, broken);
            broken["wind"]["another"] = 2;
            judge(nameOf(c) + " = " + wrong.dump() + ", and one that was broken broken further", already, broken);
        }
        json inside = patched;
        if (json& block = inside[key]; block.is_object()) {
            block["notAKey"] = 1;
        } else if (block.is_array() && !block.empty() && block.back().is_object()) {
            block.back()["notAKey"] = 1;
        }
        judge(nameOf(c) + " with a key nothing reads", before, inside);
    }

    // What another block names, taken away or renamed; and the document itself.
    Rig rig(api::ClientKind::Test);
    pointAtB(rig);
    const json before = rig.engine.composition()->toJson();
    const auto with = [&](const std::string& what, const std::function<void(json&)>& change) {
        json patched = before;
        change(patched);
        judge(what, before, patched);
    };
    for (std::size_t i = 0; i < before.at("nodes").size(); ++i) {
        with("a node away", [&](json& d) { d["nodes"].erase(i); });
        with("a node renamed", [&](json& d) { d["nodes"][i]["name"] = "other"; });
        with("a node twice", [&](json& d) { d["nodes"].push_back(d["nodes"][i]); });
        with("a node with no name", [&](json& d) { d["nodes"][i].erase("name"); });
        with("a node of no kind", [&](json& d) { d["nodes"][i]["kind"] = "unheard"; });
    }
    for (const auto& [key, value] : before.items()) {
        with("no " + key, [&, k = key](json& d) { d.erase(k); });
        with(key + " a number", [&, k = key](json& d) { d[k] = 3; });
    }
    with("an unknown block", [](json& d) { d["notABlock"] = json::object(); });
    with("a contact rule for nobody", [](json& d) { d["contacts"]["rules"][0]["when"]["entity"] = "nobody"; });
    judge("not a scene", before, json::array());
    judge("nothing", before, json());
    judge("from nothing", json(), before);
    CHECK(judged > 700);
    CHECK(refused > 200);
}
