// Shader layers an agent writes (ADR-3186, ADR-3187): the static guard, the line mapping, and the tools' contract
// without a GPU -- the file confined to the project, a check that must have passed, one undo step, a rollback that
// takes the file back, the save, and the show's hold. The GPU half (compile, probe, preview) is
// tests/rendering/test_shader_layer_tool_gpu.cpp.

#include "ai/tool_api.hpp"
#include "api/jobs.hpp"
#include "api/session.hpp"
#include "app/edit_capture.hpp"
#include "app/engine.hpp"
#include "core/hash.hpp"
#include "shaders/shader_format.hpp"
#include "shaders/shader_safety.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <regex>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
using Catch::Approx;
namespace fs = std::filesystem;

namespace {

std::string code(const api::CallResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message << " / " << r.error->recovery);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

// A body around one statement block, with a two-line header so body line 1 is source line 3.
std::string withBody(const std::string& inside) {
    return "/*{\n\"INPUTS\": []}*/\nfn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {\n" + inside +
           "\n    return vec4<f32>(uv, 0.0, 1.0);\n}\n";
}

shaders::SafetyReport check(const std::string& source) { return shaders::checkShaderSafety(source, "t"); }

bool mentions(const shaders::SafetyReport& r, const std::string& text) {
    for (const auto& d : r.diagnostics) {
        if (d.message.find(text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

constexpr const char* kTint = R"(/*{
  "DESCRIPTION": "Tint",
  "INPUTS": [
    {"NAME": "amount", "TYPE": "float", "DEFAULT": 0.5, "MIN": 0.0, "MAX": 1.0},
    {"NAME": "tint", "TYPE": "color", "DEFAULT": [1.0, 0.5, 0.2, 1.0]}
  ]
}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let scene = textureSampleLevel(inputImage, linearSampler, uv, 0.0).rgb;
    return vec4<f32>(mix(scene, scene * inputs.tint.rgb, inputs.amount), 1.0);
}
)";

constexpr const char* kMist = R"(/*{
  "DEPTH": true,
  "INPUTS": [{"NAME": "metres", "TYPE": "float", "DEFAULT": 50.0, "MIN": 1.0, "MAX": 500.0}]
}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let scene = textureSampleLevel(inputImage, linearSampler, uv, 0.0).rgb;
    return vec4<f32>(mix(vec3<f32>(0.5), scene, exp(-sceneDistance(uv) / inputs.metres)), 1.0);
}
)";

constexpr const char* kNamed = R"(/*{
  "INPUTS": [
    {"NAME": "shape", "TYPE": "long", "VALUES": [0, 1, 4], "LABELS": ["Round", "Square", "Star"], "DEFAULT": 1},
    {"NAME": "steps", "TYPE": "long", "DEFAULT": 3, "MIN": 1, "MAX": 8}
  ]
}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    return vec4<f32>(vec3<f32>(f32(inputs.shape) / f32(inputs.steps)), 1.0);
}
)";

constexpr const char* kTintV2 = R"(/*{
  "INPUTS": [
    {"NAME": "tint", "TYPE": "color", "DEFAULT": [0.2, 0.2, 1.0, 1.0]},
    {"NAME": "amount", "TYPE": "long", "DEFAULT": 1, "MIN": 0, "MAX": 4}
  ]
}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let scene = textureSampleLevel(inputImage, linearSampler, uv, 0.0).rgb;
    return vec4<f32>(scene * inputs.tint.rgb * f32(inputs.amount), 1.0);
}
)";

struct Rig {
    fs::path root;
    fs::path work;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    fs::path folder;
    fs::path project;
    int serial = 0;

    explicit Rig(const std::string& name)
        : root(fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_sl_" + name + "_" + std::to_string(getpid()))) {
        fs::remove_all(root);
        work = root / "work";
        fs::create_directories(work);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.writeRoots = {work};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        const auto r = s->call("project.create", json{{"path", "looks/"}, {"scene", "empty"}});
        INFO(code(r));
        REQUIRE(r.success);
        folder = fs::path(r.result.at("folder").get<std::string>());
        project = fs::path(r.result.at("file").get<std::string>());
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    api::CallResult call(const char* tool, json args, const api::CallOptions& o = {}) { return s->call(tool, std::move(args), o); }

    // What a passed shader.check leaves in the session's job table (this host has no GPU to run one): the staged
    // source, its hash, and the verdict.
    std::string passedCheck(const std::string& name, const std::string& source, const std::string& stage = "post",
                            json inputs = json::object(), bool passed = true) {
        const fs::path staged = root / "staged" / std::to_string(++serial) / (name + ".wgsl");
        fs::create_directories(staged.parent_path());
        std::ofstream(staged, std::ios::binary) << source;
        const std::string id = s->jobs().create("shader.check", "capture", json::object(), "");
        s->jobs().update(id, [&](api::JobRecord& r) {
            r.state = passed ? api::JobState::Succeeded : api::JobState::Failed;
            r.request["shader"] = json{{"name", name}, {"stage", stage}, {"source", staged.string()},
                                       {"sha256", *sha256File(staged)}, {"inputs", inputs}};
            r.result = json{{"shaderCheck", json{{"passed", passed}, {"summary", passed ? "ok" : "line 9: no"},
                                                 {"diagnostics", json::array()}}}};
        });
        return id;
    }
    const shaders::ShaderLayer* layer(const std::string& name) { return engine.shaderLayers().findByName(name); }
};

} // namespace

// ---- the static guard ------------------------------------------------------------------------------------------------

TEST_CASE("loop and while are refused at their line, and a fixed for loop passes", "[shader-layer-tool][safety]") {
    {
        const auto r = check(withBody("    var n = 0;\n    loop { n = n + 1; }"));
        REQUIRE_FALSE(r.ok);
        REQUIRE_FALSE(r.diagnostics.empty());
        CHECK(r.diagnostics[0].line == 5); // header 2 lines, fn line 3, `var n` 4, `loop` 5
        CHECK(mentions(r, "'loop' is not allowed"));
    }
    {
        const auto r = check(withBody("    var n = 0;\n    while (n < 4) { n = n + 1; }"));
        REQUIRE_FALSE(r.ok);
        CHECK(r.diagnostics[0].line == 5);
        CHECK(mentions(r, "'while' is not allowed"));
    }
    {
        const auto r = check(withBody("    var s = 0.0;\n    for (var i = 0; i < 16; i++) { s += f32(i); }"));
        INFO(r.firstError());
        CHECK(r.ok);
        CHECK(r.loops == 1);
        CHECK(r.workPerPixel == 16);
    }
}

TEST_CASE("a for loop needs a bound the guard can read, a step towards it and a counter the body leaves alone",
          "[shader-layer-tool][safety]") {
    const auto refused = [](const std::string& loop, const std::string& why) {
        const auto r = check(withBody("    var s = 0.0;\n    " + loop));
        INFO(loop);
        CHECK_FALSE(r.ok);
        CHECK(mentions(r, why));
    };
    refused("for (var i = 0; i < i32(sys.time); i++) { s += 1.0; }", "has no bound");
    refused("for (var i = 0; i < 300; i++) { s += 1.0; }", "runs 300 times");
    refused("for (var i = 0; i < 16; i--) { s += 1.0; }", "steps away from its bound");
    refused("for (var i = 0; i < 16; i++) { i = 0; }", "changed inside the loop");
    refused("for (var i = 0; i < 16; i++) { i += 1; }", "changed inside the loop");
    refused("for (var i = 0; i < 16; ) { s += 1.0; }", "does not step");
    refused("for (;;) { s += 1.0; }", "first clause");
    // Bounds a reader can follow: a const, a descending count, a stride.
    const auto r = check("const TAPS = 24;\n" + withBody("    var s = 0.0;\n    for (var i = TAPS; i > 0; i -= 2) { s += 1.0; }"));
    INFO(r.firstError());
    CHECK(r.ok);
    CHECK(r.workPerPixel == 12);
}

TEST_CASE("loop work multiplies through nesting and through calls into looping functions", "[shader-layer-tool][safety]") {
    const auto nested = [](int outer, int inner) {
        return withBody(fmt::format("    var s = 0.0;\n    for (var a = 0; a < {}; a++) {{\n        for (var b = 0; b < {}; b++) {{ s += 1.0; }}\n    }}",
                                    outer, inner));
    };
    CHECK(check(nested(64, 64)).ok); // 4096: at the limit
    const auto over = check(nested(128, 64));
    CHECK_FALSE(over.ok);
    CHECK(over.workPerPixel == 8192);
    CHECK(mentions(over, "8192 times per pixel"));
    // The same work hidden in a helper called from a loop.
    const std::string helper = "fn taps() -> f32 {\n    var s = 0.0;\n    for (var i = 0; i < 128; i++) { s += 1.0; }\n    return s;\n}\n";
    const auto called = check(helper + withBody("    var s = 0.0;\n    for (var k = 0; k < 64; k++) { s += taps(); }"));
    CHECK_FALSE(called.ok);
    CHECK(called.workPerPixel == 8192);
}

TEST_CASE("bindings, storage and huge private arrays are refused", "[shader-layer-tool][safety]") {
    CHECK(mentions(check("@group(0) @binding(9) var extra: texture_2d<f32>;\n" + withBody("")), "declares every binding"));
    CHECK(mentions(check("var<storage> data: array<f32>;\n" + withBody("")), "var<storage>"));
    CHECK(mentions(check(withBody("    var big: array<f32, 65536>;")), "65536 elements"));
    CHECK(check(withBody("    var ok: array<vec4<f32>, 16>;")).ok);
}

TEST_CASE("header limits: passes, target sizes, float targets and inputs", "[shader-layer-tool][safety]") {
    const auto withPasses = [](const std::string& passes) {
        return "/*{ \"PASSES\": [" + passes + "] }*/\nfn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {\n    return vec4<f32>(1.0);\n}\n";
    };
    CHECK_FALSE(check(withPasses(R"({"TARGET": "a"}, {"TARGET": "b"}, {"TARGET": "c"}, {"TARGET": "d"}, {})")).ok);
    CHECK(check(withPasses(R"({"TARGET": "a", "WIDTH": "$WIDTH/2", "HEIGHT": "$HEIGHT/2"}, {})")).ok);
    const auto big = check(withPasses(R"({"TARGET": "a", "WIDTH": "$WIDTH*4"}, {})"));
    CHECK_FALSE(big.ok);
    CHECK(mentions(big, "no larger than the frame"));
    CHECK_FALSE(check(withPasses(R"({"TARGET": "a", "WIDTH": "100000"}, {})")).ok);
    CHECK_FALSE(check(withPasses(R"({"TARGET": "a", "FLOAT": true}, {"TARGET": "b", "FLOAT": true}, {"TARGET": "c", "FLOAT": true}, {})")).ok);
    std::string inputs;
    for (int i = 0; i < 33; ++i) {
        inputs += fmt::format("{}{{\"NAME\": \"in{}\", \"TYPE\": \"float\"}}", i == 0 ? "" : ",", i);
    }
    const auto many = check("/*{ \"INPUTS\": [" + inputs + "] }*/\nfn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {\n    return vec4<f32>(1.0);\n}\n");
    CHECK_FALSE(many.ok);
    CHECK(mentions(many, "33 INPUTS"));
    CHECK_FALSE(check(std::string(70 * 1024, ' ') + withBody("")).ok);
}

TEST_CASE("a header error names the line and column in the author's source", "[shader-layer-tool][safety]") {
    // Line 4 is missing a comma after the first input.
    const std::string source = "// my layer\n/*{\n  \"INPUTS\": [\n    {\"NAME\": \"a\", \"TYPE\": \"float\"}\n    {\"NAME\": \"b\"}\n  ]\n}*/\n"
                               "fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> { return vec4<f32>(1.0); }\n";
    const auto r = check(source);
    REQUIRE_FALSE(r.ok);
    REQUIRE(r.diagnostics.size() == 1);
    CHECK(r.diagnostics[0].where == "header");
    CHECK(r.diagnostics[0].line == 5);
    CHECK(r.diagnostics[0].column == 5);
    CHECK(mentions(r, "invalid JSON header"));
    // A header that parses but is wrong points at the header.
    const auto typed = check("\n\n/*{ \"INPUTS\": [{\"NAME\": \"a\", \"TYPE\": \"vector\"}] }*/\nfn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> { return vec4<f32>(1.0); }\n");
    REQUIRE_FALSE(typed.ok);
    CHECK(typed.diagnostics[0].line == 3);
    CHECK(mentions(typed, "unsupported input type"));
    const auto noMain = check("fn other() -> f32 { return 1.0; }\n");
    REQUIRE_FALSE(noMain.ok);
    CHECK(mentions(noMain, "mainImage"));
}

TEST_CASE("a compiler line in the generated module maps to the author's line; one in the wrapper says so",
          "[shader-layer-tool][lines]") {
    const auto parsed = shaders::parseShaderSource(kTint, "tint");
    REQUIRE(parsed.has_value());
    const std::string module = shaders::generateModuleSource(parsed->description, parsed->body);
    const std::size_t prologue = shaders::prologueLineCount(module);
    REQUIRE(prologue > 10);
    // Source line 9 is `let scene = ...` (header lines 1-7, the body starts on line 7 after "}*/").
    REQUIRE(parsed->bodyLineOffset == 7);
    const std::size_t moduleLine = prologue + (9 - parsed->bodyLineOffset) + 1;
    const std::string text = fmt::format("shader 'user:tint' failed to compile:\n  user:tint:{}:17: error: unresolved value 'scen'\n"
                                         "  user:tint:{}:3: error: in the wrapper",
                                         moduleLine, prologue + 40);
    const auto d = shaders::mapCompilerMessages(text, module, *parsed);
    REQUIRE(d.size() == 2);
    CHECK(d[0].line == 9);
    CHECK(d[0].column == 17);
    CHECK(d[0].where == "body");
    CHECK(d[0].message == "unresolved value 'scen'");
    CHECK(d[1].line == 0);
    CHECK(d[1].where == "generated");
    // The module's own text agrees: its line `moduleLine` is the author's line 9.
    std::istringstream lines(module);
    std::string line;
    for (std::size_t i = 0; i < moduleLine; ++i) {
        std::getline(lines, line);
    }
    CHECK(line.find("let scene") != std::string::npos);
}

TEST_CASE("the skill's examples pass the static guard", "[shader-layer-tool][safety][skills]") {
    std::ifstream in(fs::path(AVGEN_SOURCE_DIR) / "resources/studio-plugin/skills/shader-layers/SKILL.md");
    REQUIRE(in.good());
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::regex block("```wgsl\\n([\\s\\S]*?)```");
    int n = 0;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), block); it != std::sregex_iterator(); ++it) {
        const auto r = check((*it)[1].str());
        INFO("example " << n << ": " << r.firstError());
        CHECK(r.ok);
        ++n;
    }
    CHECK(n >= 3);
    CHECK(text.find("ADR") == std::string::npos); // no development wording in agent-facing text
}

TEST_CASE("a layer that reads depth without asking for it is told what to add, at its line", "[shader-layer-tool][safety][adr3330]") {
    const auto r = check(withBody("    let d = 1.0;\n    let far = d > sceneDistance(uv);"));
    REQUIRE_FALSE(r.ok);
    REQUIRE(r.diagnostics.size() == 1);
    CHECK(r.diagnostics[0].line == 5);
    CHECK(r.diagnostics[0].column == 19);
    CHECK(mentions(r, "\"DEPTH\": true"));
    CHECK(mentions(check(withBody("    let p = sceneCamera.position;")), "\"DEPTH\": true"));
    CHECK(check(kMist).ok);
    // Names of the author's own were always allowed, and still are.
    const auto own = check("fn sceneDistance(p: vec2<f32>) -> f32 { return p.x; }\n" + withBody("    let d = sceneDistance(uv);"));
    INFO(own.firstError());
    CHECK(own.ok);
    CHECK(check("fn f(sceneRay: f32) -> f32 { return sceneRay; }\n" + withBody("")).ok);
    CHECK(check("/*{\"INPUTS\": [{\"NAME\": \"sceneHidden\", \"TYPE\": \"float\"}]}*/\n"
                "fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> { return vec4<f32>(inputs.sceneHidden); }\n").ok);
    // With DEPTH a function of that name would be a second one.
    const auto twice = check("/*{\"DEPTH\": true}*/\nfn sceneDistance(p: vec2<f32>) -> f32 { return p.x; }\n"
                             "fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> { return vec4<f32>(1.0); }\n");
    REQUIRE_FALSE(twice.ok);
    CHECK(twice.diagnostics[0].line == 2);
    CHECK(mentions(twice, "another name"));
}

// ---- the tools, with no GPU --------------------------------------------------------------------------------------------

TEST_CASE("shader.check on a host with no GPU says so and queues nothing", "[shader-layer-tool][api]") {
    Rig rig("check");
    // The static refusal with the author's lines is covered where a GPU exists ([gpu][shader-layer-tool]); here the
    // session's GPU gate answers first, for a bad source and a good one alike.
    const auto bad = rig.call("shader.check", json{{"name", "glow"}, {"source", withBody("    loop { }")}});
    REQUIRE_FALSE(bad.success);
    CHECK(code(bad) == "UNAVAILABLE");
    CHECK(rig.s->jobs().list().empty()); // nothing queued
    // A clean source on a host with no GPU: the check cannot run, and says so.
    const auto noGpu = rig.call("shader.check", json{{"name", "tint"}, {"source", kTint}});
    REQUIRE_FALSE(noGpu.success);
    CHECK(code(noGpu) == "UNAVAILABLE");
    CHECK(rig.s->jobs().list().empty());
}

TEST_CASE("shader.add writes the checked source into the project's shaders folder and adds the layer",
          "[shader-layer-tool][api]") {
    Rig rig("add");
    const std::string id = rig.passedCheck("tint", kTint, "post", json{{"amount", {0.8}}});
    const auto r = rig.call("shader.add", json{{"check", id}});
    INFO(code(r));
    REQUIRE(r.success);
    CHECK(r.result.at("changed") == true);
    CHECK(r.result.at("replaced") == false);
    CHECK(r.result.at("file") == "shaders/tint.wgsl");
    CHECK(r.result.at("inputs").at(1).at("parameter") == "shader/tint/tint");
    CHECK(fs::exists(rig.folder / "shaders" / "tint.wgsl"));
    const auto* layer = rig.layer("tint");
    REQUIRE(layer != nullptr);
    CHECK(layer->stage == shaders::LayerStage::Post);
    auto* amount = rig.engine.params().find("shader/tint/amount");
    REQUIRE(amount != nullptr);
    CHECK(amount->baseComponent(0) == Approx(0.8f));
    // The controls are parameters: parameter.set reaches them.
    REQUIRE(rig.call("parameter.set", json{{"path", "shader/tint/amount"}, {"value", 0.25}}).success);
    CHECK(amount->baseComponent(0) == Approx(0.25f));
    // shader.list reports it.
    const auto list = rig.call("shader.list", json::object());
    REQUIRE(list.success);
    CHECK(list.result.at("layers").at(0).at("name") == "tint");
    CHECK(list.result.at("layers").at(0).at("inputs").at(0).at("value").get<float>() == Approx(0.25f));
}

TEST_CASE("shader.add refuses a check that failed, is unknown, or whose source changed", "[shader-layer-tool][api]") {
    Rig rig("refuse");
    CHECK(code(rig.call("shader.add", json{{"check", "job-99"}})) == "NOT_FOUND");
    const std::string failed = rig.passedCheck("tint", kTint, "post", json::object(), false);
    CHECK(code(rig.call("shader.add", json{{"check", failed}})) == "FAILED_PRECONDITION");
    const std::string id = rig.passedCheck("tint", kTint);
    const fs::path staged = rig.s->jobs().get(id)->request.at("shader").at("source").get<std::string>();
    std::ofstream(staged, std::ios::binary | std::ios::app) << "\n// edited after the check\n";
    CHECK(code(rig.call("shader.add", json{{"check", id}})) == "FAILED_PRECONDITION");
    CHECK(rig.engine.shaderLayers().size() == 0);
    CHECK_FALSE(fs::exists(rig.folder / "shaders" / "tint.wgsl"));
}

TEST_CASE("the layer's file stays inside the project: links are refused and nothing is overwritten",
          "[shader-layer-tool][api][paths]") {
    SECTION("a shaders folder that links out is refused") {
        Rig rig("link");
        const fs::path outside = rig.root / "outside";
        fs::create_directories(outside);
        fs::create_directory_symlink(outside, rig.folder / "shaders");
        const auto r = rig.call("shader.add", json{{"check", rig.passedCheck("tint", kTint)}});
        CHECK(code(r) == "PERMISSION_DENIED");
        // Refused by the tool's own link check (the session's write sandbox would refuse it next, with other words).
        CHECK(r.error->message.find("shaders folder is a link") != std::string::npos);
        CHECK(fs::is_empty(outside));
        CHECK(rig.engine.shaderLayers().size() == 0);
    }
    SECTION("a file of that name with other bytes is kept; the layer gets the next name") {
        Rig rig("taken");
        fs::create_directories(rig.folder / "shaders");
        std::ofstream(rig.folder / "shaders" / "tint.wgsl") << "// the person's own file\n";
        const auto r = rig.call("shader.add", json{{"check", rig.passedCheck("tint", kTint)}});
        INFO(code(r));
        REQUIRE(r.success);
        CHECK(r.result.at("file") == "shaders/tint-2.wgsl");
        std::ifstream kept(rig.folder / "shaders" / "tint.wgsl");
        CHECK(std::string((std::istreambuf_iterator<char>(kept)), std::istreambuf_iterator<char>()) == "// the person's own file\n");
    }
    SECTION("a file of that name that links out is skipped") {
        Rig rig("filelink");
        fs::create_directories(rig.folder / "shaders");
        const fs::path victim = rig.root / "victim.txt";
        std::ofstream(victim) << "keep";
        fs::create_symlink(victim, rig.folder / "shaders" / "tint.wgsl");
        const auto r = rig.call("shader.add", json{{"check", rig.passedCheck("tint", kTint)}});
        INFO(code(r));
        REQUIRE(r.success);
        CHECK(r.result.at("file") == "shaders/tint-2.wgsl");
        std::ifstream v(victim);
        CHECK(std::string((std::istreambuf_iterator<char>(v)), std::istreambuf_iterator<char>()) == "keep");
    }
}

TEST_CASE("a new version replaces the layer of that name and keeps the inputs that kept name and type",
          "[shader-layer-tool][api]") {
    Rig rig("replace");
    REQUIRE(rig.call("shader.add", json{{"check", rig.passedCheck("tint", kTint)}}).success);
    REQUIRE(rig.call("parameter.set", json{{"path", "shader/tint/tint"}, {"value", {0.1, 0.9, 0.3, 1.0}}}).success);
    REQUIRE(rig.call("parameter.set", json{{"path", "shader/tint/amount"}, {"value", 0.7}}).success);
    const auto r = rig.call("shader.add", json{{"check", rig.passedCheck("tint", kTintV2)}});
    INFO(code(r));
    REQUIRE(r.success);
    CHECK(r.result.at("replaced") == true);
    CHECK(r.result.at("file") == "shaders/tint-2.wgsl");
    CHECK(fs::exists(rig.folder / "shaders" / "tint.wgsl")); // the old version stays, for undo
    REQUIRE(rig.engine.shaderLayers().size() == 1);
    auto* tint = rig.engine.params().find("shader/tint/tint");
    REQUIRE(tint != nullptr);
    CHECK(tint->baseComponent(1) == Approx(0.9f)); // same name, same type: kept
    auto* amount = rig.engine.params().find("shader/tint/amount");
    REQUIRE(amount != nullptr);
    CHECK(amount->baseComponent(0) == Approx(1.0f)); // now a long: back to its default
}

TEST_CASE("each shader edit is one undo step, and undo of a removal brings the layer back with its values",
          "[shader-layer-tool][api][undo]") {
    Rig rig("undo");
    ui::EditHistory history;
    {
        app::EditCapture capture;
        capture.begin(rig.engine);
        REQUIRE(rig.call("shader.add", json{{"check", rig.passedCheck("tint", kTint)}}).success);
        history.push(capture.finish(rig.engine, "Add layer"));
    }
    REQUIRE(history.undoSize() == 1);
    REQUIRE(rig.call("parameter.set", json{{"path", "shader/tint/amount"}, {"value", 0.33}}).success);
    {
        app::EditCapture capture;
        capture.begin(rig.engine);
        REQUIRE(rig.call("shader.remove", json{{"name", "tint"}}).success);
        history.push(capture.finish(rig.engine, "Remove layer"));
    }
    CHECK(rig.layer("tint") == nullptr);
    CHECK(rig.engine.params().find("shader/tint/amount") == nullptr);
    REQUIRE(history.undo(rig.engine).ok());
    REQUIRE(rig.layer("tint") != nullptr);
    REQUIRE(rig.engine.params().find("shader/tint/amount") != nullptr);
    CHECK(rig.engine.params().find("shader/tint/amount")->baseComponent(0) == Approx(0.33f));
    REQUIRE(history.undo(rig.engine).ok()); // the add
    CHECK(rig.layer("tint") == nullptr);
    REQUIRE(history.redo(rig.engine).ok());
    CHECK(rig.layer("tint") != nullptr);
}

TEST_CASE("undo of an edit to a layer that reads depth gives back its source, stage and value",
          "[shader-layer-tool][api][undo][adr3330]") {
    Rig rig("undodepth");
    ui::EditHistory history;
    const auto step = [&](const char* label, const char* tool, const json& args) {
        app::EditCapture capture;
        capture.begin(rig.engine);
        REQUIRE(rig.call(tool, args).success);
        history.push(capture.finish(rig.engine, label));
    };
    const auto depth = [&] { return rig.layer("mist")->parsed.description.depth; };
    step("Add layer", "shader.add", json{{"check", rig.passedCheck("mist", kMist)}});
    REQUIRE(rig.call("parameter.set", json{{"path", "shader/mist/metres"}, {"value", 80.0}}).success);
    step("Move layer", "shader.set", json{{"name", "mist"}, {"stage", "late"}});
    step("Replace layer", "shader.add", json{{"check", rig.passedCheck("mist", kTint, "background")}});
    REQUIRE(rig.layer("mist") != nullptr);
    CHECK_FALSE(depth());
    CHECK(rig.layer("mist")->stage == shaders::LayerStage::Background);
    REQUIRE(history.undo(rig.engine).ok()); // the replacement
    CHECK(depth());
    CHECK(rig.layer("mist")->stage == shaders::LayerStage::Late);
    CHECK(rig.layer("mist")->moduleSource.find("sceneDepthImage") != std::string::npos);
    REQUIRE(rig.engine.params().find("shader/mist/metres") != nullptr);
    CHECK(rig.engine.params().find("shader/mist/metres")->baseComponent(0) == Approx(80.0f));
    REQUIRE(history.undo(rig.engine).ok()); // the move
    CHECK(rig.layer("mist")->stage == shaders::LayerStage::Post);
    REQUIRE(history.redo(rig.engine).ok());
    REQUIRE(history.redo(rig.engine).ok());
    CHECK_FALSE(depth());
}

TEST_CASE("a rolled-back transaction takes the layer out and its new file with it", "[shader-layer-tool][api][undo]") {
    Rig rig("rollback");
    const auto begun = rig.call("transaction.begin", json{{"label", "look"}});
    REQUIRE(begun.success);
    api::CallOptions in;
    in.transaction = begun.result.at("id").get<std::string>();
    const std::string id = rig.passedCheck("tint", kTint);
    REQUIRE(rig.call("shader.add", json{{"check", id}}, in).success);
    REQUIRE(rig.layer("tint") != nullptr);
    REQUIRE(fs::exists(rig.folder / "shaders" / "tint.wgsl"));
    REQUIRE(rig.call("transaction.rollback", json{{"id", *in.transaction}}).success);
    CHECK(rig.layer("tint") == nullptr);
    CHECK_FALSE(fs::exists(rig.folder / "shaders" / "tint.wgsl"));
}

TEST_CASE("a layer that reads depth cannot become a background layer, and is listed, undone and reopened as one that does",
          "[shader-layer-tool][api][undo][adr3330]") {
    Rig rig("depth");
    REQUIRE(rig.call("shader.add", json{{"check", rig.passedCheck("mist", kMist)}}).success);
    REQUIRE(rig.call("shader.add", json{{"check", rig.passedCheck("tint", kTint)}}).success);
    const auto listed = rig.call("shader.list", json::object());
    REQUIRE(listed.success);
    CHECK(listed.result.at("layers").at(0).at("depth") == true);
    CHECK(listed.result.at("layers").at(1).at("depth") == false);
    CHECK(code(rig.call("shader.set", json{{"name", "mist"}, {"stage", "background"}})) == "INVALID_ARGUMENTS");
    CHECK(rig.layer("mist")->stage == shaders::LayerStage::Post);
    REQUIRE(rig.call("shader.set", json{{"name", "mist"}, {"stage", "late"}}).success);
    REQUIRE(rig.call("project.save", json::object()).success);
    REQUIRE(rig.call("project.open", json{{"path", rig.project.string()}, {"ifDirty", "discard"}}).success);
    REQUIRE(rig.layer("mist") != nullptr);
    CHECK(rig.layer("mist")->parsed.description.depth);
    CHECK(rig.layer("mist")->stage == shaders::LayerStage::Late);
}

TEST_CASE("shader.set switches, restages and reorders; the layers save and reopen with their names and values",
          "[shader-layer-tool][api]") {
    Rig rig("save");
    REQUIRE(rig.call("shader.add", json{{"check", rig.passedCheck("tint", kTint)}}).success);
    REQUIRE(rig.call("shader.add", json{{"check", rig.passedCheck("second", kTint, "late")}}).success);
    REQUIRE(rig.call("shader.set", json{{"name", "second"}, {"position", 0}}).success);
    const auto off = rig.call("shader.set", json{{"name", "tint"}, {"enabled", false}, {"stage", "background"}});
    REQUIRE(off.success);
    CHECK(off.result.at("layers") == json::array({"second", "tint"}));
    CHECK(code(rig.call("shader.set", json{{"name", "nope"}, {"enabled", true}})) == "NOT_FOUND");
    REQUIRE(rig.call("parameter.set", json{{"path", "shader/second/amount"}, {"value", 0.9}}).success);
    REQUIRE(rig.call("project.save", json::object()).success);
    const auto reopened = rig.call("project.open", json{{"path", rig.project.string()}, {"ifDirty", "discard"}});
    INFO(code(reopened));
    REQUIRE(reopened.success);
    const auto& layers = rig.engine.shaderLayers().layers();
    REQUIRE(layers.size() == 2);
    CHECK(layers[0]->name == "second");
    CHECK(layers[0]->stage == shaders::LayerStage::Late);
    CHECK(layers[1]->name == "tint");
    CHECK_FALSE(layers[1]->enabled);
    CHECK(layers[1]->stage == shaders::LayerStage::Background);
    REQUIRE(rig.engine.params().find("shader/second/amount") != nullptr);
    CHECK(rig.engine.params().find("shader/second/amount")->baseComponent(0) == Approx(0.9f));
}

namespace {

// A layer and a meter value set by hand, which belong to the project whatever scene it holds.
void setProjectValues(Rig& rig) {
    REQUIRE(rig.call("shader.add", json{{"check", rig.passedCheck("tint", kTint)}}).success);
    REQUIRE(rig.call("parameter.set", json{{"path", "shader/tint/amount"}, {"value", 0.9}}).success);
    REQUIRE(rig.call("parameter.set", json{{"path", "shader/tint/tint"}, {"value", {0.1, 0.2, 0.3, 1.0}}}).success);
    REQUIRE(rig.call("parameter.set", json{{"path", "music/meter/phraseBars"}, {"value", 8}}).success);
}

// The values in the copy a render loads, and in the project once saved and reopened.
void checkValuesKept(Rig& rig, const std::string& after) {
    const auto holds = [](const fs::path& file, const char* what) {
        INFO(what);
        app::Engine read(app::EngineMode::Offline); // what a render loads with
        REQUIRE(read.loadProject(file).has_value());
        const auto* amount = read.params().find("shader/tint/amount");
        const auto* tint = read.params().find("shader/tint/tint");
        const auto* bars = read.params().find("music/meter/phraseBars");
        REQUIRE(amount != nullptr);
        REQUIRE(tint != nullptr);
        REQUIRE(bars != nullptr);
        CHECK(amount->baseComponent(0) == Approx(0.9f));
        CHECK(tint->baseComponent(2) == Approx(0.3f));
        CHECK(bars->baseComponent(0) == Approx(8.0f));
    };
    INFO(after);
    const fs::path copy = rig.work / (after + ".json");
    REQUIRE(rig.engine.writeProjectCopy(copy).has_value());
    holds(copy, "the render's copy");
    REQUIRE(rig.engine.saveProject(rig.project).has_value());
    holds(rig.project, "the saved project");
}

fs::path otherScene(const Rig& rig) {
    const fs::path file = rig.folder / "other.scene.json";
    std::ofstream(file) << R"({"format":"avgen-scene","version":1,"name":"other","nodes":[]})";
    return file;
}

} // namespace

TEST_CASE("a new composition keeps a layer's and the meter's values", "[shader-layer-tool][save][swap]") {
    Rig rig("swap-new");
    setProjectValues(rig);
    rig.engine.newComposition();
    checkValuesKept(rig, "new-composition");
}

TEST_CASE("loading another scene keeps a layer's and the meter's values", "[shader-layer-tool][save][swap]") {
    Rig rig("swap-load");
    setProjectValues(rig);
    REQUIRE(rig.engine.loadComposition(otherScene(rig)).has_value());
    checkValuesKept(rig, "scene-load");
}

TEST_CASE("patching the scene document, and undoing it, keeps a layer's and the meter's values",
          "[shader-layer-tool][save][swap][undo]") {
    Rig rig("swap-patch");
    setProjectValues(rig);
    ui::EditHistory history;
    {
        app::EditCapture capture;
        capture.begin(rig.engine);
        const auto r = rig.call("document.patch",
                                json{{"document", "scene"},
                                     {"patch", json::array({{{"op", "replace"},
                                                             {"path", "/environment/background"},
                                                             {"value", {1.0, 0.0, 0.0}}}})}});
        INFO(code(r));
        REQUIRE(r.success);
        history.push(capture.finish(rig.engine, "Patch the scene"));
    }
    checkValuesKept(rig, "patch");
    REQUIRE(history.undo(rig.engine).ok());
    checkValuesKept(rig, "undo");
}

TEST_CASE("undoing an edit made before the scene was replaced keeps a layer's values",
          "[shader-layer-tool][save][swap][undo]") {
    Rig rig("swap-undo");
    setProjectValues(rig);
    rig.engine.newComposition();
    ui::EditHistory history;
    {
        app::EditCapture capture;
        capture.begin(rig.engine);
        REQUIRE(rig.call("shader.remove", json{{"name", "tint"}}).success);
        history.push(capture.finish(rig.engine, "Remove layer"));
    }
    REQUIRE(history.undo(rig.engine).ok());
    checkValuesKept(rig, "undo-remove");
}

TEST_CASE("replacing the scene does not turn the scene's own values into the project's",
          "[shader-layer-tool][save][swap]") {
    Rig rig("swap-own");
    REQUIRE(rig.call("shader.add", json{{"check", rig.passedCheck("tint", kTint)}}).success);
    REQUIRE(rig.engine.loadComposition(otherScene(rig)).has_value());
    REQUIRE(rig.engine.saveProject(rig.project).has_value());
    std::ifstream in(rig.project);
    const json saved = json::parse(in);
    INFO(saved.at("parameters").dump());
    CHECK(saved.at("parameters").empty()); // nothing was set by hand, so a later scene edit still reaches it
}

TEST_CASE("during a show the shader edits are held for an outside client and the list still answers",
          "[shader-layer-tool][api][live]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    host.setShowPredicate([] { return true; }, [] { return std::optional<double>(3.0); });
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Mcp, "k", "1"};
    o.policy = api::HostPolicy::Live;
    auto s = api::Session::create(std::move(o), host);
    REQUIRE(s.has_value());
    (*s)->pump();
    const std::vector<std::pair<std::string, json>> calls{{"shader.check", json{{"name", "x"}, {"source", kTint}}},
                                                          {"shader.add", json{{"check", "job-1"}}},
                                                          {"shader.set", json{{"name", "x"}, {"enabled", true}}},
                                                          {"shader.remove", json{{"name", "x"}}}};
    for (const auto& [tool, args] : calls) {
        const auto r = (*s)->call(tool, args);
        INFO(tool << ": " << r.toWire().dump());
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Busy);
        CHECK(r.error->details.at("liveShow") == "never");
    }
    CHECK((*s)->call("shader.list", json::object()).success);
}

TEST_CASE("a layer's opacity is listed, set, saved, and comes back with an undone removal", "[shader-layer-tool][api][undo][adr3390]") {
    Rig rig("opacity");
    REQUIRE(rig.call("shader.add", json{{"check", rig.passedCheck("tint", kTint)}}).success);
    REQUIRE(rig.call("parameter.set", json{{"path", "shader/tint/opacity"}, {"value", 0.4}}).success);
    const auto listed = rig.call("shader.list", json::object());
    REQUIRE(listed.success);
    const json fade = listed.result.at("layers").at(0).at("opacity");
    CHECK(fade.at("parameter") == "shader/tint/opacity");
    CHECK(fade.at("value").get<float>() == Approx(0.4f));
    // A route moves it like any other parameter.
    const auto routed = rig.call("modulation.create", json{{"source", "audio.bass"}, {"target", "shader/tint/opacity"}, {"amount", 0.5}});
    INFO(code(routed));
    CHECK(routed.success);

    ui::EditHistory history;
    app::EditCapture capture;
    capture.begin(rig.engine);
    REQUIRE(rig.call("shader.remove", json{{"name", "tint"}}).success);
    history.push(capture.finish(rig.engine, "Remove layer"));
    CHECK(rig.engine.params().find("shader/tint/opacity") == nullptr);
    REQUIRE(history.undo(rig.engine).ok());
    REQUIRE(rig.engine.params().find("shader/tint/opacity") != nullptr);
    CHECK(rig.engine.params().find("shader/tint/opacity")->baseComponent(0) == Approx(0.4f));

    REQUIRE(rig.call("project.save", json::object()).success);
    app::Engine read(app::EngineMode::Offline);
    REQUIRE(read.loadProject(rig.project).has_value());
    REQUIRE(read.params().find("shader/tint/opacity") != nullptr);
    CHECK(read.params().find("shader/tint/opacity")->baseComponent(0) == Approx(0.4f));
}

TEST_CASE("an agent reads the names of a choice, and the value stays a number", "[shader-layer-tool][choices]") {
    Rig rig("choices");
    REQUIRE(rig.call("shader.add", json{{"check", rig.passedCheck("named", kNamed)}}).success);
    const json names = {{{"value", 0}, {"name", "Round"}}, {{"value", 1}, {"name", "Square"}}, {{"value", 4}, {"name", "Star"}}};
    const auto listed = rig.call("shader.list", json::object());
    REQUIRE(listed.success);
    const json inputs = listed.result.at("layers").at(0).at("inputs");
    CHECK(inputs.at(0).at("choices") == names);
    CHECK_FALSE(inputs.at(1).contains("choices"));
    const auto read = rig.call("parameter.get", json{{"paths", {"shader/named/shape", "shader/named/steps"}}});
    INFO(read.toWire().dump());
    REQUIRE(read.success);
    CHECK(read.result.at("parameters").at(0).at("choices") == names);
    CHECK_FALSE(read.result.at("parameters").at(1).contains("choices"));
    // Between two of them it is still a value: a route or a pad may leave it there.
    REQUIRE(rig.call("parameter.set", json{{"path", "shader/named/shape"}, {"value", 3}}).success);
    CHECK(rig.engine.params().find("shader/named/shape")->baseComponent(0) == 3.0f);
}

TEST_CASE("a layer that reads an image redraws one layer over the picture", "[shader-layer-tool][adr3394]") {
    constexpr const char* kShift = R"(/*{ "INPUTS": [{"NAME": "words", "TYPE": "image"}, {"NAME": "by", "TYPE": "float", "DEFAULT": 0.1}] }*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    return textureSampleLevel(words, linearSampler, uv - vec2<f32>(inputs.by, 0.0), 0.0);
}
)";
    Rig rig("over");
    const auto title = rig.call("overlay.text", json{{"name", "title"}, {"text", "NIGHT"}});
    REQUIRE(title.success);
    const auto id = title.result.at("id").get<std::uint32_t>();
    const std::string checked = rig.passedCheck("shift", kShift, "over");
    rig.s->jobs().update(checked, [&](api::JobRecord& r) { r.request["shader"]["layer"] = id; });
    REQUIRE(rig.call("shader.add", json{{"check", checked}}).success);
    const auto listed = [&] { return rig.call("shader.list", json::object()).result.at("layers").at(0); };
    CHECK(listed().at("stage") == "over");
    CHECK(listed().at("images").at("words") == json{{"id", id}, {"name", "title"}});
    CHECK(listed().at("inputs").size() == 1);

    // Another name is the same layer; a layer that goes is missed, and undoing that is enough.
    rig.engine.layers().find(id)->name = "artist";
    CHECK(listed().at("images").at("words").at("name") == "artist");
    REQUIRE(rig.engine.saveProject(rig.project).has_value());
    app::Engine again(app::EngineMode::Offline);
    REQUIRE(again.loadProject(rig.project).has_value());
    REQUIRE(again.shaderLayers().findByName("shift") != nullptr);
    CHECK(again.shaderLayers().findByName("shift")->source == id);
    const json before = rig.engine.projectBlock("composition");
    REQUIRE(rig.call("overlay.remove", json{{"id", id}}).success);
    CHECK(listed().contains("error"));
    REQUIRE(rig.engine.applyProjectBlocks({{"composition", before}}).has_value());
    CHECK_FALSE(listed().contains("error"));

    // Another layer; and it has no other stage.
    const auto plate = rig.call("overlay.shape", json{{"name", "plate"}, {"shape", "rectangle"}});
    REQUIRE(plate.success);
    REQUIRE(rig.call("shader.set", json{{"name", "shift"}, {"images", {{"words", "plate"}}}}).success);
    CHECK(listed().at("images").at("words").at("id") == plate.result.at("id"));
    CHECK_FALSE(rig.call("shader.set", json{{"name", "shift"}, {"stage", "post"}}).success);
    REQUIRE(rig.call("shader.add", json{{"check", rig.passedCheck("tint", kTint)}}).success);
    CHECK_FALSE(rig.call("shader.set", json{{"name", "tint"}, {"stage", "over"}}).success);
    CHECK_FALSE(rig.call("shader.set", json{{"name", "tint"}, {"images", {{"words", "plate"}}}}).success);
}

TEST_CASE("a look picker crosses between effects on the same words", "[looks][adr3394]") {
    Rig rig("pickover");
    const auto title = rig.call("overlay.text", json{{"name", "title"}, {"text", "NIGHT"}});
    REQUIRE(title.success);
    json layers = json::array();
    for (const char* name : {"one", "two"}) {
        const fs::path file = rig.folder / (std::string(name) + ".wgsl");
        std::ofstream(file) << "/*{ \"INPUTS\": [{\"NAME\": \"words\", \"TYPE\": \"image\"}] }*/\n"
                               "fn mainImage(uv: vec2<f32>, p: vec2<f32>) -> vec4<f32> { return textureSampleLevel(words, linearSampler, uv, 0.0); }\n";
        layers.push_back({{"name", name}, {"path", file.string()}, {"stage", "over"}, {"source", title.result.at("id")}});
    }
    REQUIRE(rig.engine.applyProjectBlocks({{"shaders", layers}}).has_value());
    const auto made = rig.call("look_picker.set", json{{"name", "effect"}, {"transition", 1.0}, {"slots", {{{"name", "effect"}, {"kind", "layers"}, {"options", {{{"layer", "one"}}, {{"layer", "two"}}}}}}}});
    INFO(made.toWire().dump());
    REQUIRE(made.success);
    double t = 0.0;
    const auto run = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            t += 1.0 / 60.0;
            rig.engine.update(FrameTime{t, 1.0 / 60.0, static_cast<std::uint64_t>(t * 60.0)});
        }
    };
    const auto shares = [&] { return std::pair{rig.engine.shaderLayers().findByName("one")->opacity, rig.engine.shaderLayers().findByName("two")->opacity}; };
    run(2);
    const auto first = shares();
    CHECK(first.first + first.second == 1.0f);
    REQUIRE(rig.engine.lookPickers().next("effect"));
    run(30);
    const auto between = shares();
    CHECK(between.first > 0.1f);
    CHECK(between.second > 0.1f);
    CHECK(std::abs(between.first + between.second - 1.0f) < 0.01f);
    run(60);
    CHECK(shares() == std::pair{first.second, first.first});
}
