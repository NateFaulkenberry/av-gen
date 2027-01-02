// Shader layers an agent writes, on the GPU (ADR-3186, ADR-3187, ADR-3188): shader.check compiles, probes and previews
// a layer through an EngineHost with its real GPU half, as `avgen call` drives it; shader.add puts it in the project;
// a render.capture of the project then draws it, and its input parameter changes the pixels.
//
// The fixture is a box on a dark background. The test layer replaces the right half of the frame with its `tint` input
// and leaves the left half alone, so a frame says at a glance whether the layer is drawn, where, and with which value.
// With AVGEN_SHADER_LAYER_DUMP set to a folder, the previews and captures are copied there.

#include "rendering/shader_probe.hpp"
#include "api/engine_host.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "app/offline_render.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <regex>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr const char* kScene = R"({
  "format": "avgen-scene", "version": 1, "name": "shaderlayers",
  "camera": { "mode": 1, "position": [-3.0, 1.5, 6.0], "target": [0.0, 0.0, 0.0], "fov": 45.0 },
  "environment": { "background": [0.02, 0.02, 0.05] },
  "lights": [ { "name": "key", "type": "directional", "direction": [-0.5, -0.7, -0.4], "intensity": 3.0 } ],
  "nodes": [
    { "name": "box", "kind": "procedural", "procedural": {
        "source": { "kind": "box", "size": [2, 1, 1] },
        "material": { "emissiveColor": [1, 0.5, 0.2], "emissiveIntensity": 1.5 } } }
  ]
})";

// The right half of the frame becomes `tint`; the left half is the scene.
constexpr const char* kSplit = R"(/*{
  "DESCRIPTION": "Right half tinted",
  "INPUTS": [
    {"NAME": "tint", "TYPE": "color", "DEFAULT": [0.0, 0.6, 0.0, 1.0]}
  ]
}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let scene = textureSampleLevel(inputImage, linearSampler, uv, 0.0);
    if (uv.x > 0.5) {
        return vec4<f32>(inputs.tint.rgb, 1.0);
    }
    return scene;
}
)";

// Line 8 refers to a name that does not exist.
constexpr const char* kBroken = R"(/*{
  "INPUTS": [
    {"NAME": "amount", "TYPE": "float", "DEFAULT": 0.5}
  ]
}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let scene = textureSampleLevel(inputImage, linearSampler, uv, 0.0);
    return scene * inputs.amount * missingThing;
}
)";

// Bounded (within every static limit) and costly: 4096 loop trips per pixel of long dependent arithmetic.
constexpr const char* kHeavy = R"(
fn burn(x: f32) -> f32 {
    var v = x;
    v = sin(v * 1.31 + 0.7); v = cos(v * 1.73 + 0.3); v = sin(v * 2.11 + 0.1); v = cos(v * 1.17 + 0.9);
    v = sin(v * 1.37 + 0.2); v = cos(v * 1.91 + 0.4); v = sin(v * 2.31 + 0.6); v = cos(v * 1.57 + 0.8);
    v = sin(v * 1.33 + 0.5); v = cos(v * 1.79 + 0.1); v = sin(v * 2.17 + 0.3); v = cos(v * 1.13 + 0.7);
    v = sin(v * 1.39 + 0.9); v = cos(v * 1.97 + 0.2); v = sin(v * 2.37 + 0.4); v = cos(v * 1.51 + 0.6);
    return v;
}
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    var acc = uv.x + uv.y;
    for (var a = 0; a < 64; a++) {
        for (var b = 0; b < 64; b++) {
            acc = burn(acc + f32(b) * 0.001) + burn(acc * 0.5) + burn(acc + 0.25) + burn(acc - 0.25);
        }
    }
    return vec4<f32>(acc, acc, acc, 1.0);
}
)";

fs::path freshDir(const std::string& name) {
    const fs::path d = testsupport::processTempDir() / ("shader_layer_tool_gpu_" + name);
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d);
    return fs::weakly_canonical(d);
}

void dump(const fs::path& file, const std::string& as) {
    if (const char* dir = std::getenv("AVGEN_SHADER_LAYER_DUMP"); dir != nullptr && *dir != '\0') {
        std::error_code ec;
        fs::create_directories(dir, ec);
        fs::copy_file(file, fs::path(dir) / as, fs::copy_options::overwrite_existing, ec);
    }
}

struct Rgb {
    double r = 0, g = 0, b = 0;
};

// The mean colour (0..1) of a rectangle of an 8-bit image, in fractions of its size.
Rgb mean(const fs::path& png, double x0, double y0, double x1, double y1) {
    auto img = assets::loadImage(png, false);
    REQUIRE(img.has_value());
    const auto w = img->width;
    const auto h = img->height;
    const std::size_t channels = img->data.size() / (static_cast<std::size_t>(w) * h);
    REQUIRE(channels >= 3);
    Rgb out;
    std::size_t n = 0;
    for (auto y = static_cast<std::uint32_t>(y0 * h); y < static_cast<std::uint32_t>(y1 * h); ++y) {
        for (auto x = static_cast<std::uint32_t>(x0 * w); x < static_cast<std::uint32_t>(x1 * w); ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * w + x) * channels;
            out.r += img->data[i] / 255.0;
            out.g += img->data[i + 1] / 255.0;
            out.b += img->data[i + 2] / 255.0;
            ++n;
        }
    }
    REQUIRE(n > 0);
    out.r /= static_cast<double>(n);
    out.g /= static_cast<double>(n);
    out.b /= static_cast<double>(n);
    return out;
}

struct Rig {
    fs::path root;
    std::unique_ptr<api::EngineHost> host;
    std::unique_ptr<api::Session> session;

    explicit Rig(const std::string& name) {
        static bool logInit = false;
        if (!logInit) {
            log::init(log::Level::Warn);
            logInit = true;
        }
        root = freshDir(name);
        std::ofstream(root / "layers.scene.json") << kScene;
        const json doc{{"format", "avgen-project"},
                       {"version", 4},
                       {"assets", {{"scene", {{"kind", "composition"}, {"path", "layers.scene.json"}}}}},
                       {"render", {{"width", 320}, {"height", 180}, {"fps", 24}, {"output", "png"}}}};
        std::ofstream(root / "layers.json") << doc.dump(1);
        api::EngineHostOptions o;
        app::GpuBackendOptions gpuOptions;
        gpuOptions.shaderSearchDirs = {fs::path(AVGEN_SHADER_SOURCE_DIR)};
        gpuOptions.pipelineCache = false;
        o.renderBackend = app::gpuRenderBackendFactory(std::move(gpuOptions));
        o.gpuLockPath = root / "avgen-gpu.lock"; // the suite already runs under the machine's lock
        host = std::make_unique<api::EngineHost>(std::move(o));
        host->bindHostThread();
        api::SessionOptions so;
        so.client = api::ClientInfo{api::ClientKind::Test, "shader-layer-gpu", "1"};
        so.permissions.readRoots = {root};
        so.permissions.writeRoots = {root};
        auto s = api::Session::create(std::move(so), *host);
        REQUIRE(s.has_value());
        session = std::move(*s);
        require("project.open", json{{"path", (root / "layers.json").string()}});
    }
    ~Rig() {
        if (session) {
            session->close();
        }
    }
    api::CallResult require(const std::string& tool, const json& args) {
        api::CallResult r = session->call(tool, args);
        INFO(tool << ": " << r.toWire().dump().substr(0, 3000));
        REQUIRE(r.success);
        return r;
    }
    // A job tool's record once it is over.
    json waited(const api::CallResult& started) {
        REQUIRE(started.job.has_value());
        const api::CallResult w = session->call("job.wait", json{{"id", *started.job}, {"timeoutMs", 600'000}});
        INFO(w.toWire().dump().substr(0, 3000));
        REQUIRE(w.success);
        return w.result;
    }
    json check(const std::string& name, const std::string& source, json extra = json::object()) {
        json args{{"name", name}, {"source", source}, {"width", 320}, {"time", 0.0}};
        args.update(extra);
        return waited(require("shader.check", args));
    }
    fs::path capture(const std::string& file) {
        const json done = waited(require("render.capture", json{{"frame", 0}, {"fps", 24}, {"width", 320}, {"height", 180},
                                                                {"history", "seek"}, {"tier", "realtime"}, {"path", file}}));
        INFO(done.dump().substr(0, 2000));
        REQUIRE(done.at("state") == "succeeded");
        return fs::path(done.at("outputs").at(0).at("path").get<std::string>());
    }
};

} // namespace

namespace {
double distance(const Rgb& a, const Rgb& b) { return std::abs(a.r - b.r) + std::abs(a.g - b.g) + std::abs(a.b - b.b); }
} // namespace

TEST_CASE("A layer that looks too slow is timed again before it is refused", "[shader-layer-tool][adr3500]") {
    const rendering::ShaderProbeOptions options;
    int rounds = 0;
    const auto timed = [&](auto large) {
        rounds = 0;
        return rendering::shaderCost([&rounds, large](std::uint32_t w, std::uint32_t, double& best) {
            best = w == 64 ? 0.2 : large(rounds++);
            return true;
        }, options);
    };
    // As measured on a GPU that had just woken: 29 ms a frame by the first round, 0.06 ms a moment later.
    auto cost = timed([](int n) { return n == 0 ? 3.4 : 0.207; });
    REQUIRE(cost);
    CHECK(cost->msAt1080p < 1.0);
    CHECK(rounds == 2);
    // One that is quick at once is not timed twice.
    CHECK(timed([](int) { return 0.3; })->msAt1080p < options.refuseMsAt1080p);
    CHECK(rounds == 1);
    // One that is slow stays slow, and the trying ends.
    CHECK(timed([](int) { return 4.0; })->msAt1080p > options.refuseMsAt1080p);
    CHECK(rounds > 10);
    CHECK(rounds < 60);
    CHECK(timed([](int) { return 400.0; })->msAt1080p > options.refuseMsAt1080p);
    CHECK(rounds == 1);
    // 40 ms a frame is too slow for what an assistant writes, and not for what came with somebody's project; 120 ms is for both.
    const auto at = [](double ms) {
        return [ms](std::uint32_t w, std::uint32_t, double& best) {
            best = w == 64 ? 0.2 : 0.2 + ms * (640.0 * 360.0 - 64.0 * 36.0) / (1920.0 * 1080.0);
            return true;
        };
    };
    const rendering::ShaderProbeOptions arrived = rendering::arrivedProbe();
    CHECK(options.refuseMsAt1080p == 25.0);
    CHECK(arrived.refuseMsAt1080p == 100.0);
    CHECK(arrived.timeoutSeconds == options.timeoutSeconds);
    CHECK(rendering::shaderCost(at(24.0), options)->tooSlow == false);
    CHECK(rendering::shaderCost(at(40.0), options)->tooSlow);
    CHECK(rendering::shaderCost(at(40.0), arrived)->tooSlow == false);
    CHECK(rendering::shaderCost(at(99.0), arrived)->tooSlow == false);
    CHECK(rendering::shaderCost(at(120.0), arrived)->tooSlow);
    // A frame that did not finish ends it.
    CHECK_FALSE(rendering::shaderCost([](std::uint32_t, std::uint32_t, double&) { return false; }, options));
}

TEST_CASE("shader.check compiles, times and previews a layer; shader.add puts it in the project and its input drives it",
          "[gpu][shader-layer-tool]") {
    Rig rig("flow");
    const fs::path before = rig.capture("renders/before.png");
    dump(before, "01-scene-without-layer.png");

    const json checked = rig.check("split", kSplit);
    INFO(checked.dump().substr(0, 3000));
    REQUIRE(checked.at("state") == "succeeded");
    const json& verdict = checked.at("result").at("shaderCheck");
    CHECK(verdict.at("passed") == true);
    CHECK(verdict.at("compiled") == true);
    CHECK(verdict.at("estimatedMsAt1080p").get<double>() < 25.0);
    CHECK(verdict.at("msAt640x360").get<double>() > 0.0);
    const fs::path preview = checked.at("outputs").at(0).at("path").get<std::string>();
    dump(preview, "02-check-preview.png");
    // The preview has the layer: right half green, left half the scene as it was.
    const Rgb right = mean(preview, 0.6, 0.1, 0.95, 0.9);
    // The engine's tone map and grade run after a post layer, so the green is not pure: compare channels, not levels.
    CHECK(right.g > 0.3);
    CHECK(right.g > right.r + 0.3);
    CHECK(right.g > right.b + 0.3);
    const Rgb leftNow = mean(preview, 0.05, 0.1, 0.45, 0.9);
    const Rgb leftBefore = mean(before, 0.05, 0.1, 0.45, 0.9);
    CHECK(distance(leftNow, leftBefore) < 0.05);
    // The check changed nothing in the project.
    CHECK(rig.host->engine().shaderLayers().size() == 0);
    const fs::path stillBefore = rig.capture("renders/still-before.png");
    CHECK(distance(mean(stillBefore, 0.6, 0.1, 0.95, 0.9), mean(before, 0.6, 0.1, 0.95, 0.9)) < 0.05);

    // Added, it is drawn by every render of the project; its input is a parameter.
    const auto added = rig.require("shader.add", json{{"check", checked.at("id")}});
    CHECK(added.result.at("file") == "shaders/split.wgsl");
    const fs::path with = rig.capture("renders/with-layer.png");
    dump(with, "03-project-with-layer.png");
    CHECK(mean(with, 0.6, 0.1, 0.95, 0.9).g > 0.3);
    rig.require("parameter.set", json{{"path", "shader/split/tint"}, {"value", {0.8, 0.0, 0.0, 1.0}}});
    const fs::path red = rig.capture("renders/red.png");
    dump(red, "04-input-set-red.png");
    const Rgb redRight = mean(red, 0.6, 0.1, 0.95, 0.9);
    CHECK(redRight.r > 0.3);
    CHECK(redRight.r > redRight.g + 0.3);
    // Off again: the scene.
    rig.require("shader.set", json{{"name", "split"}, {"enabled", false}});
    const fs::path off = rig.capture("renders/off.png");
    CHECK(distance(mean(off, 0.6, 0.1, 0.95, 0.9), mean(before, 0.6, 0.1, 0.95, 0.9)) < 0.05);
}

TEST_CASE("a compile error fails the check with the line in the author's source, and adds nothing", "[gpu][shader-layer-tool]") {
    Rig rig("broken");
    const json checked = rig.check("broken", kBroken);
    INFO(checked.dump().substr(0, 3000));
    REQUIRE(checked.at("state") == "failed");
    CHECK(checked.at("error").at("code") == "INVALID_ARGUMENTS");
    const json& verdict = checked.at("result").at("shaderCheck");
    CHECK(verdict.at("passed") == false);
    CHECK(verdict.at("compiled") == false);
    REQUIRE_FALSE(verdict.at("diagnostics").empty());
    const json& first = verdict.at("diagnostics").at(0);
    CHECK(first.at("line") == 8);
    CHECK(first.at("where") == "body");
    CHECK(first.at("message").get<std::string>().find("missingThing") != std::string::npos);
    CHECK(checked.at("outputs").empty()); // no preview rendered
    const auto add = rig.session->call("shader.add", json{{"check", checked.at("id")}});
    REQUIRE_FALSE(add.success);
    CHECK(add.error->code == ai::ToolErrorCode::FailedPrecondition);
    CHECK(rig.host->engine().shaderLayers().size() == 0);
}

TEST_CASE("an unbounded loop is refused with the author's line before any GPU work, and nothing is queued",
          "[gpu][shader-layer-tool]") {
    Rig rig("unbounded");
    const std::string source = "/*{ \"DESCRIPTION\": \"spins\" }*/\n"
                               "fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {\n"
                               "    var x = 0.0;\n"
                               "    loop { x = x + 1.0; }\n"
                               "    return vec4<f32>(x);\n"
                               "}\n";
    const auto jobsBefore = rig.session->jobs().list().size();
    const auto bad = rig.session->call("shader.check", json{{"name", "spin"}, {"source", source}});
    REQUIRE_FALSE(bad.success);
    CHECK(bad.error->code == ai::ToolErrorCode::InvalidArguments);
    REQUIRE(bad.error->details.contains("diagnostics"));
    CHECK(bad.error->details.at("diagnostics").at(0).at("line") == 4);
    // Names are identifiers: no path in them. An input the header does not declare is refused too.
    for (const char* name : {"../evil", "a/b", "", "9lives", "x.y"}) {
        const auto r = rig.session->call("shader.check", json{{"name", name}, {"source", kSplit}});
        INFO(name);
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::InvalidArguments);
    }
    const auto input = rig.session->call("shader.check", json{{"name", "split"}, {"source", kSplit}, {"inputs", {{"tnt", 0.2}}}});
    REQUIRE_FALSE(input.success);
    CHECK(input.error->code == ai::ToolErrorCode::InvalidArguments);
    CHECK(rig.session->jobs().list().size() == jobsBefore); // nothing queued
    CHECK(rig.host->engine().shaderLayers().size() == 0);
}

TEST_CASE("a bounded but costly layer is timed on the GPU and refused over the frame budget", "[gpu][shader-layer-tool]") {
    Rig rig("heavy");
    const json checked = rig.check("heavy", kHeavy);
    INFO(checked.dump().substr(0, 3000));
    REQUIRE(checked.at("state") == "failed");
    const json& verdict = checked.at("result").at("shaderCheck");
    CHECK(verdict.at("compiled") == true);
    CHECK(verdict.at("overBudget") == true);
    CHECK(verdict.at("timedOut") == false);
    CHECK(verdict.at("estimatedMsAt1080p").get<double>() > 25.0);
}

TEST_CASE("the skill's examples compile and draw", "[gpu][shader-layer-tool][skills]") {
    Rig rig("skill");
    std::ifstream in(fs::path(AVGEN_SOURCE_DIR) / "resources/studio-plugin/skills/shader-layers/SKILL.md");
    REQUIRE(in.good());
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::regex block("```wgsl\\n([\\s\\S]*?)```");
    int n = 0;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), block); it != std::sregex_iterator(); ++it, ++n) {
        const std::string source = (*it)[1].str();
        if (source.find("fn surface(") != std::string::npos) {
            continue; // on a model: test_surface_shader_gpu.cpp
        }
        json more = json::object();
        if (source.find("\"TYPE\": \"image\"") != std::string::npos) { // ADR-3394: an effect on words, so there are some
            const auto words = rig.session->call("overlay.text", json{{"name", "title"}, {"text", "NIGHT DRIVE"}, {"size", 0.2}});
            REQUIRE(words.success);
            more["images"] = {{"words", "title"}};
            more["inputs"] = {{"strength", 1.0}}; // at its default the words are whole
        }
        const json checked = rig.check(fmt::format("example{}", n), source, more);
        INFO("example " << n << ": " << checked.dump().substr(0, 3000));
        CHECK(checked.at("state") == "succeeded");
        if (checked.at("state") == "succeeded") {
            dump(fs::path(checked.at("outputs").at(0).at("path").get<std::string>()), fmt::format("skill-example-{}.png", n));
        }
    }
    CHECK(n >= 3);
}

TEST_CASE("shader.check of an effect on words asks which words", "[gpu][shader-layer-tool][adr3394]") {
    const std::string shift = "/*{ \"INPUTS\": [{\"NAME\": \"words\", \"TYPE\": \"image\"}] }*/\n"
                              "fn mainImage(uv: vec2<f32>, p: vec2<f32>) -> vec4<f32> { return textureSampleLevel(words, linearSampler, uv, 0.0); }\n";
    const std::string plain = "fn mainImage(uv: vec2<f32>, p: vec2<f32>) -> vec4<f32> { return textureSampleLevel(inputImage, linearSampler, uv, 0.0); }\n";
    Rig rig("over");
    const auto refused = [&](const std::string& source, json more, const char* word) {
        json args{{"name", "shift"}, {"source", source}};
        args.update(more);
        const auto r = rig.session->call("shader.check", args);
        INFO(r.toWire().dump());
        REQUIRE_FALSE(r.success);
        CHECK(r.toWire().dump().find(word) != std::string::npos);
    };
    refused(shift, {{"images", {{"words", "title"}}}}, "overlay.text"); // there are no words yet
    REQUIRE(rig.session->call("overlay.text", json{{"name", "title"}, {"text", "NIGHT"}}).success);
    refused(shift, json::object(), "images");
    refused(shift, {{"images", {{"words", "tittle"}}}}, "'title'"); // says which there are
    refused(shift, {{"images", {{"words", "title"}}}, {"stage", "late"}}, "over");
    refused(plain, {{"images", {{"words", "title"}}}}, "TYPE image");
    refused(plain, {{"stage", "over"}}, "TYPE image");
    const json checked = rig.check("shift", shift, {{"images", {{"words", "title"}}}});
    INFO(checked.dump().substr(0, 2000));
    REQUIRE(checked.at("state") == "succeeded");
    REQUIRE(rig.session->call("shader.add", json{{"check", checked.at("id")}}).success);
}
