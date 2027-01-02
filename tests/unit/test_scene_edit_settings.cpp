// An edit of the scene rebuilds it. The settings that are not the scene's own -- the Response controls of a project with
// live input among them -- go through that with their values, and so does everything aimed at them.

#include "app/ai_edit_sink.hpp"
#include "app/edit_capture.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/scene_states.hpp"
#include "ai/tool_api.hpp"
#include "api/describe.hpp"
#include "api/session.hpp"
#include "core/time.hpp"
#include "params/parameter_set.hpp"
#include "params/serialization.hpp"
#include "params/timeline.hpp"
#include "scene/composition.hpp"
#include "support/gltf_fixture.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
using Catch::Approx;
namespace fs = std::filesystem;

namespace {

const std::map<std::string, float> kResponse{
    {"sonic/response/sensitivity", 0.75f}, {"sonic/response/transient", 0.7f}, {"sonic/response/release", 0.65f}};

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_scenesettings_" + name + "_" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return fs::weakly_canonical(dir);
}

std::string code(const api::CallResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

fs::path writeModel(const std::string& name, float height) {
    std::vector<testsupport::GlbMesh> meshes(1);
    meshes[0].node = "Body";
    meshes[0].material = "Body";
    testsupport::appendBox(meshes[0], {-0.5f, 0.0f, -0.5f}, {0.5f, height, 0.5f});
    return testsupport::writeMeshesGlb(name, meshes);
}

bool contains(const json& list, const std::string& value) {
    return std::find(list.begin(), list.end(), json(value)) != list.end();
}

const json kFloor = {{"name", "floor"},
                     {"kind", "procedural"},
                     {"procedural", {{"source", {{"kind", "box"}, {"size", {10.0, 0.1, 10.0}}}}}}};

// A project with live input settings, two models of its own ("one.glb" on the node `column`, "two.glb" on none) and a
// second node, over a real session with the editor's undo history.
struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    app::EditSystem edits;
    std::unique_ptr<api::Session> s;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    FixedStepClock clock{30.0};
    std::string two;

    explicit Rig(const std::string& name) : root(freshDir(name)) {
        const fs::path read = root / "exports";
        const fs::path write = root / "work";
        fs::create_directories(read);
        fs::create_directories(write);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.readRoots = {read};
        o.permissions.writeRoots = {write};
        o.policy = api::HostPolicy::Authoring;
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        ok("project.create", json{{"path", "piece/"}, {"scene", "empty"}});
        const std::string unique = name + std::to_string(getpid());
        fs::copy_file(writeModel("one_" + unique, 4.0f), read / "one.glb", fs::copy_options::overwrite_existing);
        fs::copy_file(writeModel("two_" + unique, 2.0f), read / "two.glb", fs::copy_options::overwrite_existing);
        const auto one = ok("asset.import", json{{"file", (read / "one.glb").string()}});
        two = ok("asset.import", json{{"file", (read / "two.glb").string()}}).result.at("id").get<std::string>();
        ok("scene.create_node", json{{"name", "column"}, {"asset", one.result.at("id")}});
        const auto floor = patch(json::array({{{"op", "add"}, {"path", "/nodes/-"}, {"value", kFloor}}}));
        INFO(code(floor));
        REQUIRE(floor.success);
        REQUIRE(engine.applyProjectBlocks({{"sonic", json::object()}}).has_value());
        edits.attach(&engine);
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, s->transactionSink());
        REQUIRE(s->setTransactionSink(sink.get()).has_value());
    }
    ~Rig() {
        if (s) {
            (void)s->setTransactionSink(nullptr);
        }
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    api::CallResult call(const std::string& tool, const json& args, const api::CallOptions& o = {}) {
        return s->call(tool, args, o);
    }
    api::CallResult ok(const std::string& tool, const json& args, const api::CallOptions& o = {}) {
        auto r = call(tool, args, o);
        INFO(tool << ": " << code(r) << "\n" << args.dump().substr(0, 2000));
        REQUIRE(r.success);
        return r;
    }
    api::CallResult patch(const json& ops, bool dryRun = false, const api::CallOptions& o = {}) {
        return call("document.patch", json{{"document", "scene"}, {"patch", ops}, {"dryRun", dryRun}, {"detail", true}}, o);
    }
    std::string nodePath(const std::string& name, const std::string& leaf = {}) {
        const json nodes = engine.composition()->toJson().at("nodes");
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            if (nodes[i].value("name", std::string{}) == name) {
                return fmt::format("/nodes/{}{}{}", i, leaf.empty() ? "" : "/", leaf);
            }
        }
        FAIL("no node " << name);
        return {};
    }
    // The edit a person asked for: another model on a node, by its id.
    json otherModel() {
        return json::array({{{"op", "replace"}, {"path", nodePath("column", "asset")}, {"value", two}}});
    }
    void setResponse() {
        for (const auto& [path, value] : kResponse) {
            ok("parameter.set", json{{"path", path}, {"value", value}});
        }
    }
    // The values, read from the engine at once: no frame runs in between.
    void checkResponse(const char* when) {
        for (const auto& [path, value] : kResponse) {
            const params::IParameter* p = engine.params().find(path);
            INFO(when << ": " << path);
            CHECK(p != nullptr);
            if (p != nullptr) {
                CHECK(p->baseComponent(0) == Approx(value));
            }
        }
    }
    void frame() { engine.update(engine.tick(clock)); }
    fs::path file() const { return engine.projectPath(); }
    bool undo() { return edits.execute(app::EditAction::Undo, engine); }
    bool redo() { return edits.execute(app::EditAction::Redo, engine); }
};

void checkReopened(const fs::path& file, const std::map<std::string, float>& values) {
    app::Engine read(app::EngineMode::Offline);
    read.setLiveControl(false);
    REQUIRE(read.loadProject(file).has_value());
    for (const auto& [path, value] : values) {
        const params::IParameter* p = read.params().find(path);
        INFO("reopened: " << path);
        CHECK(p != nullptr);
        if (p != nullptr) {
            CHECK(p->baseComponent(0) == Approx(value));
        }
    }
}

std::set<std::string> paths(app::Engine& engine) {
    std::set<std::string> out;
    for (const params::IParameter* p : engine.params().ordered()) {
        out.insert(p->path());
    }
    return out;
}

} // namespace

// ---- the Response controls -------------------------------------------------------------------------------------------

TEST_CASE("Another model on a node leaves the project's Response settings as they were", "[scene-edit-settings]") {
    Rig rig("asset");
    rig.setResponse();
    rig.ok("parameter.set", json{{"path", "nodes/floor/position"}, {"value", {1.0, 0.0, 0.0}}});

    const auto r = rig.patch(rig.otherModel());
    INFO(code(r));
    REQUIRE(r.success);
    INFO(r.result.dump(1));
    rig.checkResponse("after the edit");
    const json& o = r.result.at("overrides");
    CHECK(o.at("dropped").empty());
    CHECK(r.result.at("parametersRemoved").empty());
    CHECK_FALSE(r.result.contains("warnings"));
    for (const auto& [path, value] : kResponse) {
        CHECK(contains(o.at("kept"), path));
    }
    CHECK(rig.engine.params().find("nodes/floor/position")->baseComponent(0) == Approx(1.0f));
    rig.frame();
    rig.checkResponse("after a frame");
}

TEST_CASE("A scene tool that rebuilds the scene leaves the Response settings as they were", "[scene-edit-settings]") {
    Rig rig("tool");
    rig.setResponse();
    rig.ok("scene.create_node", json{{"name", "second"}, {"asset", rig.two}});
    rig.checkResponse("after scene.create_node");
}

TEST_CASE("Undo, redo and a rollback of a scene edit leave the Response settings as they were", "[scene-edit-settings]") {
    Rig rig("undo");
    rig.setResponse();
    REQUIRE(rig.patch(rig.otherModel()).success);
    rig.checkResponse("after the edit");
    REQUIRE(rig.undo());
    rig.checkResponse("after undo");
    REQUIRE(rig.redo());
    rig.checkResponse("after redo");

    const auto begun = rig.ok("transaction.begin", json{{"label", "t"}});
    api::CallOptions in;
    in.transaction = begun.result.at("id").get<std::string>();
    const json op{{"op", "remove"}, {"path", rig.nodePath("floor")}};
    REQUIRE(rig.patch(json::array({op}), false, in).success);
    rig.ok("transaction.rollback", json{{"id", *in.transaction}});
    rig.checkResponse("after a rollback");
}

TEST_CASE("A save straight after a scene edit writes the Response settings", "[scene-edit-settings]") {
    Rig rig("save");
    rig.setResponse();
    rig.ok("project.save", json::object());
    checkReopened(rig.file(), kResponse);
    REQUIRE(rig.patch(rig.otherModel()).success);
    rig.ok("project.save", json::object()); // no frame has run since the edit
    checkReopened(rig.file(), kResponse);

    const auto copy = rig.ok("project.save_as", json{{"path", "elsewhere/copy"}});
    INFO(copy.result.dump(1));
    rig.checkResponse("after a Save As");
    checkReopened(rig.file(), kResponse);
}

// ---- what is aimed at them -------------------------------------------------------------------------------------------

TEST_CASE("A route to a Response setting works on after a scene edit", "[scene-edit-settings]") {
    Rig rig("route");
    rig.ok("midi.set_channel", json{{"name", "push"}, {"rest", 1.0}});
    rig.ok("modulation.create",
           json{{"source", "control.push"}, {"target", "sonic/response/sensitivity"}, {"amount", 0.25}});
    const auto moved = [&] {
        const params::IParameter* p = rig.engine.params().find("sonic/response/sensitivity");
        REQUIRE(p != nullptr);
        return p->finalComponent(0) - p->baseComponent(0);
    };
    for (int i = 0; i < 30; ++i) rig.frame();
    const float before = moved();
    REQUIRE(before > 0.1f);
    REQUIRE(rig.patch(rig.otherModel()).success);
    for (int i = 0; i < 30; ++i) rig.frame();
    CHECK(moved() == Approx(before).margin(1e-3));
    REQUIRE(rig.undo());
    for (int i = 0; i < 30; ++i) rig.frame();
    CHECK(moved() == Approx(before).margin(1e-3));
}

TEST_CASE("A timeline track on a Response setting works on after a scene edit", "[scene-edit-settings]") {
    Rig rig("track");
    params::Track track;
    track.target = "sonic/response/sensitivity";
    track.addKey({.time = 0.0, .value = {0.9f}});
    rig.engine.timeline().addTrack(track);
    rig.engine.rebind();
    const auto played = [&] {
        const params::IParameter* p = rig.engine.params().find("sonic/response/sensitivity");
        REQUIRE(p != nullptr);
        return p->finalComponent(0);
    };
    rig.frame();
    REQUIRE(played() == Approx(0.9f));
    REQUIRE(rig.patch(rig.otherModel()).success);
    rig.frame();
    CHECK(played() == Approx(0.9f));
    REQUIRE(rig.undo());
    rig.frame();
    CHECK(played() == Approx(0.9f));
}

TEST_CASE("A MIDI mapping to a Response setting works on after a scene edit", "[scene-edit-settings]") {
    Rig rig("midi");
    rig.ok("midi.add_mapping", json{{"kind", "cc"}, {"number", 21}, {"parameter", "sonic/response/sensitivity"},
                                    {"min", 0.0}, {"max", 1.0}});
    const auto turn = [&](std::uint8_t value) {
        rig.engine.control().injectMidi(std::array<std::uint8_t, 3>{0xB0, 21, value});
        rig.frame();
        const params::IParameter* p = rig.engine.params().find("sonic/response/sensitivity");
        REQUIRE(p != nullptr);
        return p->baseComponent(0);
    };
    REQUIRE(turn(127) == Approx(1.0f));
    REQUIRE(rig.patch(rig.otherModel()).success);
    CHECK(turn(0) == Approx(0.0f));
    CHECK(turn(127) == Approx(1.0f));
}

// ---- every setting there is ------------------------------------------------------------------------------------------

// The list is whatever the engine has registered, so a setting added later is in it without a change here. The project
// has one of everything that registers settings of its own.
TEST_CASE("Every setting the engine has is there, with its value, after the scene is rebuilt", "[scene-edit-settings]") {
    Rig rig("guard");
    const auto sourceNames = [&] {
        return std::array{rig.engine.addSource("lfo", "wobble").name(), rig.engine.addSource("noise", "drift").name()};
    }();
    app::WorldMacro macro;
    macro.name = "energy";
    macro.label = "Energy";
    rig.engine.setWorldMacro(macro);
    const fs::path shader = rig.root / "work" / "layer.wgsl";
    std::ofstream(shader) << "/*{ \"INPUTS\": [ { \"NAME\": \"tint\", \"TYPE\": \"float\", \"DEFAULT\": 0.5 } ] }*/\n"
                             "fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> { return "
                             "vec4<f32>(inputs.tint, 0.0, 0.0, 1.0); }\n";
    REQUIRE(rig.engine.addShaderLayer(shader, shaders::LayerStage::Background).has_value());
    CHECK(rig.ok("project.get_state", json::object()).result.value("shaderLayers", 0) == 1);
    rig.ok("project.save", json::object());

    // What no tool adds goes in through the file, as a project that has it opens.
    const fs::path file = rig.file();
    json doc;
    std::ifstream(file) >> doc;
    doc["palette"] = json::parse(R"({"states": [{"name": "a", "colors": {"key": [1, 0, 0]}, "scalars": {}},
                                               {"name": "b", "colors": {"key": [0, 0, 1]}, "scalars": {}}],
                                     "bindings": [], "selector": {"select": 0, "transition": 4.0}})");
    doc["composition"] = json{{"version", 1},
                              {"layers", json::array({{{"id", 1}, {"kind", "text"}, {"name", "title"}, {"text", "x"}},
                                                      {{"id", 2}, {"kind", "shape"}, {"name", "bar"}}})}};
    std::ofstream(file) << doc.dump(1);
    rig.ok("project.open", json{{"path", file.string()}});
    rig.frame();

    app::Engine& engine = rig.engine;
    const std::set<std::string> before = paths(engine);
    // One of everything is really there.
    for (const char* start : {"sonic/response/", "palette/", "music/meter/", "audio/", "post/", "temporal/", "camera/",
                              "shader/", "layers/", "nodes/"}) {
        INFO(start);
        CHECK(std::any_of(before.begin(), before.end(), [&](const std::string& p) { return p.starts_with(start); }));
    }
    for (const std::string& name : {sourceNames[0], sourceNames[1], std::string("energy")}) {
        INFO(name);
        CHECK(std::any_of(before.begin(), before.end(), [&](const std::string& p) { return p.find(name) != std::string::npos; }));
    }

    // Every saved setting outside the scene's own objects gets a value that is not its default.
    std::map<std::string, float> set;
    for (params::IParameter* p : engine.params().ordered()) {
        if (!p->flags().serialized || p->path().starts_with("nodes/")) {
            continue;
        }
        const float now = p->baseComponent(0);
        for (const float v : {p->softMin(0) + 0.6f * (p->softMax(0) - p->softMin(0)), p->hardMin(0), p->hardMax(0), now + 1.0f}) {
            if (!std::isfinite(v)) {
                continue;
            }
            p->setBaseComponent(0, v);
            if (p->baseComponent(0) != now) {
                break;
            }
        }
        INFO(p->path());
        CHECK(p->baseComponent(0) != now);
        set[p->path()] = p->baseComponent(0);
    }
    REQUIRE(set.size() > 50);
    const auto check = [&](const char* when) {
        const std::set<std::string> after = paths(engine);
        for (const std::string& path : before) {
            INFO(when << ": " << path);
            CHECK(after.contains(path));
        }
        for (const auto& [path, value] : set) {
            if (const params::IParameter* p = engine.params().find(path); p != nullptr) {
                INFO(when << ": " << path);
                CHECK(p->baseComponent(0) == Approx(value));
            }
        }
    };
    const std::size_t routes = engine.modulator().routes().size();

    const json rename = json::array({{{"op", "add"}, {"path", "/name"}, {"value", "renamed"}}});
    const auto dry = rig.patch(rename, true);
    REQUIRE(dry.success);
    CHECK(dry.result.at("parametersRemoved") == json::array());
    CHECK(dry.result.at("parametersAdded") == json::array());
    const auto r = rig.patch(rename);
    INFO(code(r));
    REQUIRE(r.success);
    CHECK(r.result.at("parametersRemoved") == json::array());
    CHECK(r.result.at("overrides").at("dropped") == json::array());
    check("after the edit");
    CHECK(engine.modulator().routes().size() == routes);
    REQUIRE(rig.undo());
    check("after undo");
    rig.ok("project.save", json::object());
    checkReopened(file, set);
}

// ---- what the answer says --------------------------------------------------------------------------------------------

TEST_CASE("A scene edit names the values that went with what it removed", "[scene-edit-settings]") {
    Rig rig("named");
    rig.ok("parameter.set", json{{"path", "nodes/floor/scale"}, {"value", {2.0, 1.0, 2.0}}});
    const auto r = rig.patch(json::array({{{"op", "remove"}, {"path", rig.nodePath("floor")}}}));
    REQUIRE(r.success);
    INFO(r.summary << "\n" << r.result.dump(1));
    CHECK(contains(r.result.at("overrides").at("dropped"), "nodes/floor/scale"));
    CHECK(r.summary.find("nodes/floor/scale") != std::string::npos);
    CHECK_FALSE(r.result.contains("warnings")); // the edit took the floor away: nothing to warn of
}

TEST_CASE("A scene edit warns of a set value it lost for no reason of its own", "[scene-edit-settings]") {
    Rig rig("warned");
    // A setting that nothing registers again: what a forgotten one is.
    rig.engine.params().add(params::ParamDesc<float>{.path = "test/forgotten", .defaultValue = 0.0f, .hardMin = 0.0f, .hardMax = 1.0f});
    rig.ok("parameter.set", json{{"path", "test/forgotten"}, {"value", 0.5}});
    const auto r = rig.patch(rig.otherModel());
    REQUIRE(r.success);
    INFO(r.summary << "\n" << r.result.dump(1));
    CHECK(r.summary.find("test/forgotten") != std::string::npos);
    REQUIRE(r.result.contains("warnings"));
    CHECK(r.result.at("warnings").dump().find("test/forgotten") != std::string::npos);
}

TEST_CASE("A dry run predicts the settings the edit then adds and removes", "[scene-edit-settings]") {
    Rig rig("dry");
    rig.setResponse();
    rig.engine.addSource("lfo", "wobble"); // the project's, and newer than the scene that is open
    const json lamp{{"name", "lamp"}, {"type", "point"}, {"position", {0.0, 3.0, 0.0}}, {"intensity", 5.0}};
    const json ops = json::array({{{"op", "remove"}, {"path", rig.nodePath("floor")}},
                                  {{"op", "add"}, {"path", "/lights"}, {"value", json::array({lamp})}}});
    const auto dry = rig.patch(ops, true);
    INFO(code(dry));
    REQUIRE(dry.success);
    const auto real = rig.patch(ops);
    REQUIRE(real.success);
    CHECK(dry.result.at("parametersRemoved") == real.result.at("parametersRemoved"));
    CHECK(dry.result.at("parametersAdded") == real.result.at("parametersAdded"));
    CHECK(contains(real.result.at("parametersRemoved"), "nodes/floor/scale"));

    // The lamp was built with the scene that is open now, and goes with it.
    const json out = json::array({{{"op", "remove"}, {"path", "/lights"}}});
    const auto dryOut = rig.patch(out, true);
    REQUIRE(dryOut.success);
    const auto realOut = rig.patch(out);
    REQUIRE(realOut.success);
    CHECK(dryOut.result.at("parametersRemoved") == realOut.result.at("parametersRemoved"));
    CHECK(contains(realOut.result.at("parametersRemoved"), "lights/lamp/intensity"));
    CHECK(contains(real.result.at("parametersAdded"), "lights/lamp/intensity"));
}
