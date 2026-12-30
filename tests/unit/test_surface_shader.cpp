// Surface shaders without a GPU (ADR-3345): a shader layer of the stage "surface" draws a model's surface. The file
// format, what the guard refuses, the two modules made from one body, the line an author's mistake is reported on, and
// the tools' contract: the model it names, one undo step, save and reopen, Save As. What it draws is
// tests/rendering/test_surface_shader_gpu.cpp.

#include "ai/tool_api.hpp"
#include "api/engine_host.hpp"
#include "api/jobs.hpp"
#include "api/session.hpp"
#include "app/edit_capture.hpp"
#include "app/engine.hpp"
#include "core/hash.hpp"
#include "params/parameter_set.hpp"
#include "pathtrace/snapshot.hpp"
#include "scene/composition.hpp"
#include "scene/route_liveness.hpp"
#include "shaders/shader_format.hpp"
#include "shaders/shader_layers.hpp"
#include "shaders/shader_safety.hpp"
#include "shaders/surface_shader.hpp"
#include "support/tiny_gltf.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
using Catch::Approx;
namespace fs = std::filesystem;

namespace {

// Line 9 is `let wave`, line 10 the first use of the author's own `ripple`.
constexpr const char* kRipple = R"(/*{
  "DESCRIPTION": "Ripples that run over the model",
  "INPUTS": [
    {"NAME": "amount", "TYPE": "float", "DEFAULT": 0.5, "MIN": 0.0, "MAX": 2.0},
    {"NAME": "tint", "TYPE": "color", "DEFAULT": [0.2, 0.8, 1.0, 1.0]}
  ]
}*/
fn ripple(x: f32) -> f32 { return sin(x * 12.0 - sys.time * 3.0); }
fn surface(p: SurfacePoint, base: Surface) -> Surface {
    var s = base;
    let wave = ripple(p.local.y);
    s.emission = base.emission + inputs.tint.rgb * max(wave, 0.0) * inputs.amount;
    return s;
}
)";

constexpr const char* kTint = R"(fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    return textureSampleLevel(inputImage, linearSampler, uv, 0.0);
}
)";

std::string surfaceBody(const std::string& inside, const std::string& before = {}) {
    return before + "fn surface(p: SurfacePoint, base: Surface) -> Surface {\n    var s = base;\n" + inside + "\n    return s;\n}\n";
}

shaders::SafetyReport check(const std::string& source) { return shaders::checkShaderSafety(source, "t"); }

bool mentions(const shaders::SafetyReport& r, const std::string& text) {
    return std::any_of(r.diagnostics.begin(), r.diagnostics.end(),
                       [&](const auto& d) { return d.message.find(text) != std::string::npos; });
}

std::string readText(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// The lit entity shader as the renderer compiles it: pbr.wgsl with its includes put in.
std::string litSource(const std::string& file = "pbr.wgsl") {
    std::istringstream in(readText(fs::path(AVGEN_SOURCE_DIR) / "shaders" / file));
    std::string out;
    std::string line;
    while (std::getline(in, line)) {
        if (line.starts_with("#include \"")) {
            out += litSource(line.substr(10, line.find('"', 10) - 10));
        } else {
            out += line + "\n";
        }
    }
    return out;
}

std::string lineOf(const std::string& text, std::size_t number) {
    std::istringstream in(text);
    std::string line;
    for (std::size_t i = 0; i < number; ++i) {
        std::getline(in, line);
    }
    return line;
}

std::string code(const api::CallResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message << " / " << r.error->recovery);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

// A project with a two-material model ("shell" and "rim"), a second model and a primitive.
struct Rig {
    fs::path root;
    fs::path project;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    int serial = 0;
    std::uint64_t frame = 0;

    explicit Rig(const std::string& name)
        : root(fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_sfs_" + name + "_" + std::to_string(getpid()))) {
        fs::remove_all(root);
        const fs::path dir = root / "old";
        fs::create_directories(dir);
        test::writeTinyGltf(dir / "shell.gltf", {test::tinyBox("body", "skin", {-1, 0, -1}, {1, 2, 1}),
                                                 test::tinyBox("rim", "metal", {-1.2f, 2, -1.2f}, {1.2f, 2.2f, 1.2f})});
        test::writeTinyGltf(dir / "stone.gltf", {test::tinyBox("stone", "rock", {-1, 0, -1}, {1, 1, 1})});
        const json scene{{"format", "avgen-scene"}, {"version", 1}, {"name", "models"},
                         {"nodes", json::array({{{"name", "shell"}, {"kind", "gltf"}, {"asset", "shell.gltf"}},
                                                {{"name", "stone"}, {"kind", "gltf"}, {"asset", "stone.gltf"}},
                                                {{"name", "ball"}, {"kind", "procedural"},
                                                 {"procedural", {{"source", {{"kind", "sphere"}}}}}}})}};
        std::ofstream(dir / "models.scene.json") << scene.dump(1);
        project = dir / "models.json";
        std::ofstream(project) << json{{"format", "avgen-project"}, {"version", 4},
                                       {"assets", {{"scene", {{"kind", "composition"}, {"path", "models.scene.json"}}}}}}
                                      .dump(1);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.readRoots = {root};
        o.permissions.writeRoots = {root};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        open(project);
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    void open(const fs::path& file) {
        const auto r = call("project.open", json{{"path", file.string()}, {"ifDirty", "discard"}});
        INFO(r.toWire().dump().substr(0, 2000));
        REQUIRE(r.success);
    }
    api::CallResult call(const char* tool, json args) { return s->call(tool, std::move(args)); }
    // What a passed shader.check leaves in the job table; this host has no GPU to run one.
    std::string passedCheck(const std::string& name, const std::string& source, json target) {
        const fs::path staged = root / "staged" / std::to_string(++serial) / (name + ".wgsl");
        fs::create_directories(staged.parent_path());
        std::ofstream(staged, std::ios::binary) << source;
        const std::string id = s->jobs().create("shader.check", "capture", json::object(), "");
        s->jobs().update(id, [&](api::JobRecord& r) {
            r.state = api::JobState::Succeeded;
            r.request["shader"] = json{{"name", name}, {"stage", "surface"}, {"source", staged.string()},
                                       {"sha256", *sha256File(staged)}, {"inputs", json::object()}};
            r.request["shader"].update(target);
            r.result = json{{"shaderCheck", json{{"passed", true}, {"summary", "ok"}, {"diagnostics", json::array()}}}};
        });
        return id;
    }
    api::CallResult add(const std::string& name, const json& target, const std::string& source = kRipple) {
        return call("shader.add", json{{"check", passedCheck(name, source, target)}});
    }
    const shaders::ShaderLayer* layer(const std::string& name) { return engine.shaderLayers().findByName(name); }
    json listed(const std::string& name) {
        const auto r = call("shader.list", json::object());
        REQUIRE(r.success);
        for (const json& l : r.result.at("layers")) {
            if (l.at("name") == name) {
                return l;
            }
        }
        return nullptr;
    }
    // The materials of the parts that wear any surface shader after a frame.
    std::vector<std::string> worn() {
        engine.update(FrameTime{static_cast<double>(frame) / 30.0, 1.0 / 30.0, frame});
        ++frame;
        std::vector<std::string> out;
        for (const scene::Entity& e : engine.composition()->scene().entities) {
            if (e.surfaceShader != 0) {
                out.push_back(e.materialName);
            }
        }
        std::ranges::sort(out);
        return out;
    }
};

using Names = std::vector<std::string>;

} // namespace

// ---- the file format and the guard ----------------------------------------------------------------------------------

TEST_CASE("a body that defines fn surface is a surface shader, and passes the guard", "[surface-shader]") {
    const auto r = check(kRipple);
    INFO(r.firstError());
    REQUIRE(r.ok);
    REQUIRE(r.parsed.has_value());
    CHECK(r.parsed->description.surface);
    CHECK(r.parsed->description.inputs.size() == 2);
    const auto picture = shaders::parseShaderSource(kTint, "t");
    REQUIRE(picture.has_value());
    CHECK_FALSE(picture->description.surface);
    // The word in a comment is no definition.
    const auto comment = shaders::parseShaderSource(std::string("// not a fn surface(p) at all\n") + kTint, "t");
    REQUIRE(comment.has_value());
    CHECK_FALSE(comment->description.surface);
    CHECK_FALSE(shaders::parseShaderSource("// a fn surface(p) goes here\nfn other() -> f32 { return 1.0; }\n", "t").has_value());
}

TEST_CASE("a file is loaded only at the stage its body is for", "[surface-shader]") {
    const fs::path dir = fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_sfs_stage_" + std::to_string(getpid()));
    fs::create_directories(dir);
    std::ofstream(dir / "ripple.wgsl") << kRipple;
    std::ofstream(dir / "tint.wgsl") << kTint;
    params::ParameterSet params;
    shaders::ShaderLayerSet layers(params, 0.0);
    const auto over = layers.add(dir / "ripple.wgsl", shaders::LayerStage::Post);
    REQUIRE_FALSE(over.has_value());
    CHECK(over.error().message.find("its stage is surface") != std::string::npos);
    const auto on = layers.add(dir / "tint.wgsl", shaders::LayerStage::Surface);
    REQUIRE_FALSE(on.has_value());
    CHECK(on.error().message.find("defines mainImage") != std::string::npos);
    CHECK(layers.size() == 0);
    CHECK(layers.add(dir / "ripple.wgsl", shaders::LayerStage::Surface).has_value());
    fs::remove_all(dir);
}

TEST_CASE("what a surface shader may not do is refused at its line, with what to do instead", "[surface-shader][safety]") {
    const auto refused = [](const std::string& inside, const std::string& why, const std::string& before = {}) {
        const auto r = check(surfaceBody("    " + inside, before));
        INFO(inside);
        REQUIRE_FALSE(r.ok);
        CHECK(mentions(r, why));
        if (before.empty()) {
            CHECK(r.diagnostics[0].line == 3);
        }
    };
    refused("if (p.uv.x > 0.5) { discard; }", "return an opacity");
    refused("s.roughness = fwidth(p.uv.x);", "p.pixel");
    refused("s.color = dpdx(p.position);", "p.pixel");
    refused("s.color = textureSample(inputImage, linearSampler, p.uv).rgb;", "already in `base`");
    refused("s.roughness = textureLoad(audioWaveform, vec2<i32>(0), 0).r;", "'audioWaveform' is not available"); // ADR-3395
    refused("s.roughness = 0.1;", "declared by the engine", "struct Surface { a: f32 }\n");
    refused("s.roughness = 0.1;", "declared by the engine", "fn surfaceBump(a: f32) -> f32 { return a; }\n");
    // The loop limit counts from the function the engine calls.
    const auto heavy = check(surfaceBody("    for (var a = 0; a < 128; a++) { for (var b = 0; b < 64; b++) { s.roughness += 0.001; } }"));
    CHECK_FALSE(heavy.ok);
    CHECK(mentions(heavy, "reached from surface run about 8192"));
    // Picture-only header keys.
    CHECK_FALSE(check(std::string("/*{\"DEPTH\": true}*/\n") + surfaceBody("")).ok);
    CHECK_FALSE(check(std::string("/*{\"PASSES\": [{\"TARGET\": \"a\"}, {}]}*/\n") + surfaceBody("")).ok);
    // A member or a local of the same name is the author's.
    const auto own = check(surfaceBody("    let texture = 0.5;\n    s.roughness = texture;"));
    INFO(own.firstError());
    CHECK(own.ok);
}

// ---- the modules -----------------------------------------------------------------------------------------------------

TEST_CASE("an author's names are renamed in the engine's shader, and nothing else is", "[surface-shader][module]") {
    const std::string body = "// noise is a word here\n"
                             "const SCALE = 4.0;\n"
                             "struct Wave { noise: f32, speed: f32 }\n"
                             "var<private> seed: f32;\n"
                             "fn noise(x: f32) -> f32 { return fract(sin(x * SCALE + seed)); }\n"
                             "fn surface(p: SurfacePoint, base: Surface) -> Surface {\n"
                             "    var s = base;\n"
                             "    let w = Wave(noise(p.uv.x), 1.0);\n"
                             "    s.roughness = w.noise; /* noise */\n"
                             "    return s;\n"
                             "}\n";
    const std::string out = shaders::prefixSurfaceNames(body);
    CHECK(std::ranges::count(out, '\n') == std::ranges::count(body, '\n'));
    CHECK(lineOf(out, 1) == "// noise is a word here");
    CHECK(lineOf(out, 2) == "const zu_SCALE = 4.0;");
    CHECK(lineOf(out, 3) == "struct zu_Wave { noise: f32, speed: f32 }");
    CHECK(lineOf(out, 4) == "var<private> zu_seed: f32;");
    CHECK(lineOf(out, 5) == "fn zu_noise(x: f32) -> f32 { return fract(sin(x * zu_SCALE + zu_seed)); }");
    CHECK(lineOf(out, 6) == "fn zu_surface(p: SurfacePoint, base: Surface) -> Surface {");
    CHECK(lineOf(out, 8) == "    let w = zu_Wave(zu_noise(p.uv.x), 1.0);");
    CHECK(lineOf(out, 9) == "    s.roughness = w.noise; /* noise */");
}

TEST_CASE("the engine's lit shader has every piece a surface shader replaces, once", "[surface-shader][module]") {
    const auto parsed = shaders::parseShaderSource(kRipple, "ripple");
    REQUIRE(parsed.has_value());
    const std::string lit = litSource();
    REQUIRE(lit.find("fn shadePbr") != std::string::npos);
    const auto module = shaders::spliceSurfaceIntoLitShader(lit, parsed->description, parsed->body);
    if (!module) {
        FAIL(module.error().message);
    }
    CHECK(module->find("surfaceEvaluate(ctx, base") != std::string::npos);
    CHECK(module->find("fn zu_surface(") != std::string::npos);
    // The body starts where the module says it does.
    const std::size_t prologue = shaders::prologueLineCount(*module);
    CHECK(lineOf(*module, prologue).find("user body") != std::string::npos);
    CHECK(lineOf(*module, prologue + (9 - parsed->bodyLineOffset) + 1).find("fn zu_surface") != std::string::npos);
    // A shader that changed under it is an error with the piece's name, never a model drawn half-way.
    std::string changed = lit;
    changed.replace(changed.find("programNormal = program.normal;"), 13, "otherNormal  ");
    const auto refused = shaders::spliceSurfaceIntoLitShader(changed, parsed->description, parsed->body);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message.find("programNormal = program.normal;") != std::string::npos);
}

TEST_CASE("a compiler message about a surface shader has the author's line, column and names", "[surface-shader][lines]") {
    const auto parsed = shaders::parseShaderSource(kRipple, "ripple");
    REQUIRE(parsed.has_value());
    const std::string module = shaders::generateSurfaceTestModule(parsed->description, parsed->body);
    const std::size_t prologue = shaders::prologueLineCount(module);
    // Source line 11: `    let wave = ripple(p.local.y);`, compiled as `zu_ripple(...)`: `p` is column 23 there, 26 with the prefix.
    REQUIRE(lineOf(kRipple, 11) == "    let wave = ripple(p.local.y);");
    const std::size_t moduleLine = prologue + (11 - parsed->bodyLineOffset) + 1;
    REQUIRE(lineOf(module, moduleLine) == "    let wave = zu_ripple(p.local.y);");
    const auto d = shaders::mapCompilerMessages(
        fmt::format("failed:\n  user:ripple:{}:26: error: no matching call to 'zu_ripple(vec3<f32>)'\n"
                    "  user:ripple:{}:3: error: in the wrapper",
                    moduleLine, prologue + 60),
        module, *parsed);
    REQUIRE(d.size() == 2);
    CHECK(d[0].line == 11);
    CHECK(d[0].column == 23);
    CHECK(d[0].message == "no matching call to 'ripple(vec3<f32>)'");
    CHECK(d[1].where == "generated");
    CHECK(d[1].message.find("SurfacePoint") != std::string::npos);
}

// ---- the tools -------------------------------------------------------------------------------------------------------

TEST_CASE("a surface shader goes on the model it names, on all of it or on one material", "[surface-shader][api]") {
    Rig rig("wear");
    CHECK(rig.worn().empty());
    const auto added = rig.add("ripple", json{{"node", "shell"}});
    REQUIRE(code(added) == "none");
    CHECK(rig.worn() == Names{"metal", "skin"});
    REQUIRE(rig.layer("ripple") != nullptr);
    CHECK(rig.layer("ripple")->stage == shaders::LayerStage::Surface);
    REQUIRE(rig.engine.params().find("shader/ripple/amount") != nullptr);
    REQUIRE(code(rig.call("shader.set", json{{"name", "ripple"}, {"material", "skin"}})) == "none");
    CHECK(rig.worn() == Names{"skin"});
    REQUIRE(code(rig.call("shader.set", json{{"name", "ripple"}, {"node", "stone"}})) == "none");
    CHECK(rig.worn() == Names{"rock"});
    REQUIRE(code(rig.call("shader.set", json{{"name", "ripple"}, {"enabled", false}})) == "none");
    CHECK(rig.worn().empty());
    REQUIRE(code(rig.call("shader.remove", json{{"name", "ripple"}})) == "none");
    CHECK(rig.worn().empty());
}

TEST_CASE("shader.list says what a surface shader is on, at once, and when it draws nothing", "[surface-shader][api]") {
    Rig rig("list");
    REQUIRE(code(rig.add("ripple", json{{"node", "shell"}, {"material", "skin"}})) == "none");
    const json now = rig.listed("ripple"); // no frame since the add
    CHECK(now.at("stage") == "surface");
    CHECK(now.at("node") == "shell");
    CHECK(now.at("material") == "skin");
    CHECK(now.at("parts") == 1);
    CHECK_FALSE(now.contains("error"));
    REQUIRE(code(rig.call("document.patch", json{{"document", "scene"}, {"patch", json::array({{{"op", "remove"}, {"path", "/nodes/0"}}})}})) == "none");
    const json gone = rig.listed("ripple");
    CHECK(gone.at("parts") == 0);
    REQUIRE(gone.contains("error"));
    CHECK(gone.at("error").get<std::string>().find("no node 'shell'") != std::string::npos);
    CHECK(rig.worn().empty());
}

TEST_CASE("a surface shader without a model it can be on is refused, with the models there are", "[surface-shader][api]") {
    Rig rig("target");
    const auto refusal = [&](const json& target) { // shader.check's own refusals need a GPU host: they are in the GPU half
        const auto r = rig.add("ripple", target);
        REQUIRE_FALSE(r.success);
        return r.error->message + " | " + r.error->recovery;
    };
    const auto has = [](const std::string& text, const std::string& part) {
        INFO(text);
        CHECK(text.find(part) != std::string::npos);
    };
    has(refusal(json::object()), "needs `node`");
    has(refusal(json::object()), "'shell', 'stone'");
    has(refusal(json{{"node", "shel"}}), "no node named 'shel'");
    has(refusal(json{{"node", "ball"}}), "made from a model file");
    has(refusal(json{{"node", "shell"}, {"material", "gold"}}), "'skin', 'metal'");
    CHECK(rig.engine.shaderLayers().size() == 0);
    // A picture layer takes no model, and a surface shader no other stage.
    REQUIRE(code(rig.add("ripple", json{{"node", "shell"}})) == "none");
    const auto restaged = rig.call("shader.set", json{{"name", "ripple"}, {"stage", "post"}});
    REQUIRE_FALSE(restaged.success);
    has(restaged.error->message, "it has no other stage");
    CHECK(code(rig.call("shader.set", json{{"name", "ripple"}, {"node", "ball"}})) == "INVALID_ARGUMENTS");
    CHECK(rig.layer("ripple")->node == "shell");
}

TEST_CASE("each edit of a surface shader is one undo step, its model, material and values with it", "[surface-shader][api][undo]") {
    Rig rig("undo");
    ui::EditHistory history;
    const auto step = [&](const char* label, const std::function<api::CallResult()>& edit) {
        app::EditCapture capture;
        capture.begin(rig.engine);
        REQUIRE(code(edit()) == "none");
        history.push(capture.finish(rig.engine, label));
    };
    step("Add", [&] { return rig.add("ripple", json{{"node", "shell"}, {"material", "skin"}}); });
    REQUIRE(rig.call("parameter.set", json{{"path", "shader/ripple/amount"}, {"value", 1.25}}).success);
    step("Move", [&] { return rig.call("shader.set", json{{"name", "ripple"}, {"node", "stone"}}); });
    step("Remove", [&] { return rig.call("shader.remove", json{{"name", "ripple"}}); });
    CHECK(history.undoSize() == 3);
    CHECK(rig.worn().empty());
    REQUIRE(history.undo(rig.engine).ok()); // the removal
    CHECK(rig.worn() == Names{"rock"});
    REQUIRE(rig.engine.params().find("shader/ripple/amount") != nullptr);
    CHECK(rig.engine.params().find("shader/ripple/amount")->baseComponent(0) == Approx(1.25f));
    REQUIRE(history.undo(rig.engine).ok()); // the move
    CHECK(rig.worn() == Names{"skin"});
    CHECK(rig.layer("ripple")->material == "skin");
    REQUIRE(history.undo(rig.engine).ok()); // the add
    CHECK(rig.layer("ripple") == nullptr);
    CHECK(rig.worn().empty());
    REQUIRE(history.redo(rig.engine).ok());
    CHECK(rig.worn() == Names{"skin"});
}

TEST_CASE("a surface shader is saved and reopened, and Save As takes its file along", "[surface-shader][api][saveas]") {
    Rig rig("save");
    REQUIRE(code(rig.add("ripple", json{{"node", "shell"}, {"material", "skin"}})) == "none");
    REQUIRE(rig.call("parameter.set", json{{"path", "shader/ripple/amount"}, {"value", 1.5}}).success);
    REQUIRE(code(rig.call("modulation.create", json{{"source", "audio.bass"}, {"target", "shader/ripple/amount"}, {"amount", 0.4}})) == "none");
    REQUIRE(code(rig.call("project.save", json::object())) == "none");
    const auto same = [&] {
        REQUIRE(rig.layer("ripple") != nullptr);
        CHECK(rig.layer("ripple")->stage == shaders::LayerStage::Surface);
        CHECK(rig.layer("ripple")->node == "shell");
        CHECK(rig.layer("ripple")->material == "skin");
        CHECK(rig.layer("ripple")->parseError.empty());
        REQUIRE(rig.engine.params().find("shader/ripple/amount") != nullptr);
        CHECK(rig.engine.params().find("shader/ripple/amount")->baseComponent(0) == Approx(1.5f));
        const scene::RouteAudit audit = rig.engine.auditRoutes();
        CHECK(std::any_of(audit.routes.begin(), audit.routes.end(),
                          [](const auto& e) { return e.label.find("shader/ripple/amount") != std::string::npos; }));
        CHECK(rig.worn() == Names{"skin"});
    };
    rig.open(rig.project);
    same();
    // The next save writes the same block.
    const json first = json::parse(readText(rig.project)).at("shaders");
    REQUIRE(code(rig.call("project.save", json::object())) == "none");
    CHECK(json::parse(readText(rig.project)).at("shaders") == first);
    const fs::path copy = rig.root / "new" / "copy.json";
    REQUIRE(code(rig.call("project.save_as", json{{"path", copy.string()}})) == "none");
    fs::remove_all(rig.root / "old");
    rig.open(copy);
    same();
    CHECK(rig.layer("ripple")->path.string().find("/new/") != std::string::npos);
}

TEST_CASE("a surface shader and a picture layer of one name give way to each other", "[surface-shader][api]") {
    Rig rig("name");
    REQUIRE(code(rig.add("look", json{{"node", "shell"}})) == "none");
    REQUIRE(code(rig.add("look", json{{"stage", "post"}}, kTint)) == "none");
    REQUIRE(rig.layer("look") != nullptr);
    CHECK(rig.layer("look")->stage == shaders::LayerStage::Post);
    CHECK(rig.engine.shaderLayers().size() == 1);
    CHECK(rig.worn().empty());
    REQUIRE(code(rig.add("look", json{{"node", "stone"}})) == "none");
    CHECK(rig.worn() == Names{"rock"});
}

TEST_CASE("a ninth surface shader is refused where it is switched on, and one of the eight can still be changed",
          "[surface-shader][api]") {
    Rig rig("ninth");
    for (int i = 1; i <= 8; ++i) {
        REQUIRE(code(rig.add(fmt::format("s{}", i), json{{"node", i % 2 == 0 ? "shell" : "stone"}})) == "none");
    }
    const auto ninth = rig.add("s9", json{{"node", "shell"}});
    REQUIRE_FALSE(ninth.success);
    CHECK(ninth.error->message.find("8 surface shaders") != std::string::npos);
    CHECK(ninth.error->recovery.find("'s1'") != std::string::npos);
    CHECK(rig.engine.shaderLayers().size() == 8);
    CHECK(code(rig.add("s3", json{{"node", "shell"}})) == "none"); // a new version of one of them
    CHECK(code(rig.add("over", json{{"stage", "post"}}, kTint)) == "none"); // over the picture: not one of the eight
    REQUIRE(code(rig.call("shader.set", json{{"name", "s1"}, {"enabled", false}})) == "none");
    CHECK(code(rig.add("s9", json{{"node", "shell"}})) == "none");
    CHECK_FALSE(rig.call("shader.set", json{{"name", "s1"}, {"enabled", true}}).success);
    // The check answers the same, before it takes the GPU: a host that could render, with the same project open.
    REQUIRE(code(rig.call("project.save", json::object())) == "none");
    api::EngineHostOptions o;
    o.renderBackend = []() -> std::unique_ptr<api::RenderBackend> { return nullptr; };
    o.gpuLockPath = rig.root / "avgen-gpu.lock";
    api::EngineHost able(std::move(o));
    able.bindHostThread();
    api::SessionOptions so;
    so.client = api::ClientInfo{api::ClientKind::Test, "ninth", "1"};
    so.permissions.readRoots = {rig.root};
    so.permissions.writeRoots = {rig.root};
    auto session = api::Session::create(std::move(so), able);
    REQUIRE(session.has_value());
    REQUIRE((*session)->call("project.open", json{{"path", rig.project.string()}}).success);
    const auto check = [&](const char* name) {
        return (*session)->call("shader.check", json{{"name", name}, {"source", kRipple}, {"node", "shell"}});
    };
    for (const char* name : {"s10", "s1"}) { // a new one, and one that is switched off
        const auto r = check(name);
        INFO(name << ": " << r.toWire().dump().substr(0, 600));
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::FailedPrecondition);
        CHECK(r.error->message == ninth.error->message);
    }
    const auto version = check("s3");
    INFO(version.toWire().dump().substr(0, 600));
    // A new version of one that is on is past the limit: what stops it is this host's missing GPU half.
    REQUIRE_FALSE(version.success);
    CHECK(version.error->code == ai::ToolErrorCode::Unavailable);
    (*session)->close();
}

// ---- a traced render, which cannot run one ---------------------------------------------------------------------------

namespace {

const pathtrace::Capability* surfaceRow(const pathtrace::CapabilityReport& report) {
    for (const auto& c : report.entries) {
        if (c.feature == "surface shader") {
            return &c;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("a trace names the models whose surface shader it draws plain", "[surface-shader][pathtrace]") {
    Rig rig("traced");
    REQUIRE(rig.worn().empty());
    CHECK(surfaceRow(pathtrace::buildSnapshot(rig.engine.scene()).capabilities) == nullptr);
    REQUIRE(code(rig.add("ripple", json{{"node", "shell"}, {"material", "skin"}})) == "none");
    REQUIRE(rig.worn() == Names{"skin"});
    pathtrace::SnapshotOptions hybrid;
    hybrid.rasterOwnedPassThrough = true;
    for (const auto& options : {pathtrace::SnapshotOptions{}, hybrid}) {
        const pathtrace::Snapshot snap = pathtrace::buildSnapshot(rig.engine.scene(), nullptr, 0.0, options);
        const pathtrace::Capability* row = surfaceRow(snap.capabilities);
        REQUIRE(row != nullptr);
        INFO(row->detail);
        CHECK(row->support == pathtrace::Support::Unsupported);
        CHECK(row->count == 1);
        CHECK(row->detail.find("shell") != std::string::npos);
        CHECK(row->detail.find("(skin)") != std::string::npos);
        CHECK(row->detail.find("metal") == std::string::npos);
    }
    // Before a render: render.coverage of the open project.
    const auto coverage = rig.call("render.coverage", json{{"time", 0.0}});
    INFO(coverage.toWire().dump().substr(0, 3000));
    REQUIRE(coverage.success);
    CHECK(std::ranges::any_of(coverage.result.at("findings"), [](const json& f) {
        return f.at("feature") == "surface shader" && f.at("message").get<std::string>().find("(skin)") != std::string::npos;
    }));
}

TEST_CASE("glass that wears a surface shader is traced, not passed through and lost", "[surface-shader][pathtrace]") {
    scene::Entity glass;
    glass.material.refraction.transmission = 1.0f;
    CHECK(pathtrace::rasterOwnedEntity(glass, false)); // the raster draws glass over the traced frame
    glass.surfaceShader = 1;
    CHECK_FALSE(pathtrace::rasterOwnedEntity(glass, false)); // with a shader it is not drawn as glass there
    glass.material.alphaMode = scene::AlphaMode::Blend;
    CHECK(pathtrace::rasterOwnedEntity(glass, false)); // see-through: the raster draws it, shader and all
}
