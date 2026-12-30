// Surface shaders on the GPU (ADR-3345). Through the renderer: what a body returns is what the engine lights, a body that
// returns its `base` draws the model as it was in each kind of pipeline, no other model changes, a bad number does no
// harm, and a version that does not compile leaves the last good one drawing. Through the tools: an agent's check
// compiles, previews and reports an error on its own line, and a render of a project whose surface is broken stops with
// its name.
#include "api/engine_host.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "app/hybrid_trace.hpp"
#include "app/offline_render.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "core/process_memory.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "params/parameter_set.hpp"
#include "params/run_writes.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/composition.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/scene.hpp"
#include "shaders/shader_layers.hpp"
#include "support/log_capture.hpp"
#include "support/temp_dir.hpp"
#include "support/tiny_gltf.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <glm/glm.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <regex>
#include <string>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kW = 160;
constexpr std::uint32_t kH = 80;

void initLog() {
    static bool done = false;
    if (!done) {
        log::init(log::Level::Warn);
        done = true;
    }
}

std::string surfaceSource(const std::string& inside) {
    return "/*{ \"INPUTS\": [{\"NAME\": \"tint\", \"TYPE\": \"color\", \"DEFAULT\": [0.0, 0.7, 0.0, 1.0]},\n"
           " {\"NAME\": \"amount\", \"TYPE\": \"float\", \"DEFAULT\": 1.0, \"MIN\": 0.0, \"MAX\": 4.0}] }*/\n"
           "fn surface(p: SurfacePoint, base: Surface) -> Surface {\n    var s = base;\n    " +
           inside + "\n    return s;\n}\n";
}

// Two spheres: the left one wears the shader, the right one never does.
struct Bench {
    std::unique_ptr<gpu::Context> ctx;
    std::unique_ptr<gpu::ShaderLibrary> library;
    std::unique_ptr<rendering::SceneRenderer> renderer;
    params::ParameterSet params;
    shaders::ShaderLayerSet layers{params, 0.0};
    scene::Scene scene;
    std::uint32_t id = 0;
    int serial = 0;

    Bench() {
        initLog();
        auto made = gpu::Context::create(gpu::ContextDesc{});
        if (!made) {
            SKIP("no GPU adapter available: " << made.error().message);
        }
        ctx = std::move(*made);
        library = std::make_unique<gpu::ShaderLibrary>(*ctx, std::vector<fs::path>{fs::path(AVGEN_SHADER_SOURCE_DIR)});
        renderer = std::make_unique<rendering::SceneRenderer>(*ctx, *library);
        rendering::SceneRenderer::PassToggles toggles;
        toggles.post = false;
        renderer->setPassToggles(toggles);
        REQUIRE(renderer->init().has_value());
        scene.environment.backgroundColor = {0.05f, 0.05f, 0.08f};
        const auto mesh = scene.addMesh(scene::makeIcosphere(1.0f, 4));
        for (const float x : {-1.4f, 1.4f}) {
            auto& e = scene.addEntity(x < 0 ? "left" : "right", mesh);
            e.transform.position = {x, 0.0f, 0.0f};
            e.material.baseColor = {0.6f, 0.3f, 0.2f};
            e.material.roughness = 0.4f;
            e.material.metallic = 0.3f;
            e.material.emissiveColor = {0.05f, 0.02f, 0.0f};
            e.material.emissiveIntensity = 1.0f;
        }
        scene::PunctualLight sun;
        sun.direction = glm::normalize(glm::vec3(-0.5f, -0.7f, -0.6f));
        sun.intensity = 3.0f;
        scene.addLight(sun);
        scene.camera.position = {0.0f, 0.6f, 6.0f};
        scene.camera.target = {0.0f, 0.0f, 0.0f};
    }
    void wear(const std::string& source) {
        const fs::path path = testsupport::processTempDir() / ("surface_" + std::to_string(serial++) + ".wgsl");
        std::ofstream(path) << source;
        if (id == 0) {
            const auto added = layers.add(path, shaders::LayerStage::Surface);
            REQUIRE(added.has_value());
            id = *added;
        } else {
            REQUIRE(layers.repath(id, path).has_value());
        }
        scene.entities[0].surfaceShader = id;
    }
    void takeOff() { scene.entities[0].surfaceShader = 0; }
    Result<gpu::ImageF> tryDraw() {
        const FrameTime time{};
        layers.update(time, shaders::StdUniforms{});
        const rendering::ShaderFrameInputs inputs{&layers, nullptr};
        return renderer->renderToImageFloat(scene, time, kW, kH, &inputs);
    }
    gpu::ImageF draw() {
        auto image = tryDraw();
        if (!image) {
            FAIL(image.error().message);
        }
        return std::move(*image);
    }
};

struct Diff {
    double left = 0;  // the largest difference of a channel in the left half
    double right = 0;
    int leftPixels = 0; // that differ by more than 0.02
};

Diff differ(const gpu::ImageF& a, const gpu::ImageF& b) {
    REQUIRE(a.width == b.width);
    Diff d;
    for (std::uint32_t y = 0; y < a.height; ++y) {
        for (std::uint32_t x = 0; x < a.width; ++x) {
            double most = 0;
            for (int c = 0; c < 3; ++c) {
                const double v = std::abs(static_cast<double>(a.pixel(x, y)[c]) - static_cast<double>(b.pixel(x, y)[c]));
                REQUIRE(std::isfinite(v));
                most = std::max(most, v);
            }
            double& half = x < a.width / 2 ? d.left : d.right;
            half = std::max(half, most);
            d.leftPixels += x < a.width / 2 && most > 0.02 ? 1 : 0;
        }
    }
    return d;
}

glm::vec3 middleOfLeft(const gpu::ImageF& i) {
    // The left sphere's centre: x = -1.4 at distance 6.
    const float t = std::tan(scene::Camera{}.effectiveFovY() * 0.5f);
    const auto x = static_cast<std::uint32_t>((0.5f + 0.5f * (-1.4f / (6.03f * t * static_cast<float>(kW) / kH))) * kW);
    const float* p = i.pixel(x, kH / 2);
    return {p[0], p[1], p[2]};
}

} // namespace

TEST_CASE("a surface shader changes its model, by its inputs, and no other", "[gpu][shaders][surface-shader]") {
    Bench b;
    const gpu::ImageF plain = b.draw();
    b.wear(surfaceSource("s.color = inputs.tint.rgb;"));
    const gpu::ImageF green = b.draw();
    const Diff d = differ(plain, green);
    CHECK(d.leftPixels > 500);
    CHECK(d.right == 0.0);
    const glm::vec3 g = middleOfLeft(green);
    INFO(g.x << " " << g.y << " " << g.z);
    CHECK(g.y > 2.0f * g.x);
    CHECK(g.y > 2.0f * g.z);
    params::setBaseOf(*b.layers.layers().front()->inputParams[0], {0.7f, 0.0f, 0.0f, 1.0f});
    b.params.resetFinals();
    const glm::vec3 r = middleOfLeft(b.draw());
    CHECK(r.x > 2.0f * r.y);
    // Relief is lit: a slope along x moves the light over the ball.
    b.wear(surfaceSource("s.normal = surfaceBump(base.normal, vec3<f32>(0.6 * sin(p.local.x * 20.0), 0.0, 0.0));"));
    CHECK(differ(plain, b.draw()).leftPixels > 300);
    b.wear(surfaceSource("s.emission = vec3<f32>(0.0, 0.0, 2.0);"));
    CHECK(middleOfLeft(b.draw()).z > 1.5f);
    b.takeOff();
    CHECK(b.draw().rgba == plain.rgba);
    CHECK(b.ctx->errorCount() == 0);
}

TEST_CASE("a surface shader that returns its base draws the model as it was", "[gpu][shaders][surface-shader]") {
    Bench b;
    scene::Material& m = b.scene.entities[0].material;
    const auto same = [&](const char* what) {
        b.takeOff();
        const gpu::ImageF plain = b.draw();
        b.wear(surfaceSource("return base;"));
        const Diff d = differ(plain, b.draw());
        INFO(what << ": left " << d.left << ", right " << d.right);
        CHECK(d.left < 0.004);
        CHECK(d.right == 0.0);
    };
    same("opaque");
    m.doubleSided = true;
    same("two-sided");
    m.alphaMode = scene::AlphaMode::Blend;
    m.opacity = 0.5f;
    same("blended");
    CHECK(b.ctx->errorCount() == 0);
}

TEST_CASE("a surface that is not a number falls back to the model's own", "[gpu][shaders][surface-shader]") {
    Bench b;
    const gpu::ImageF plain = b.draw();
    // Made from bits, so that no compiler can work it out: not-a-number, and infinity.
    b.wear(surfaceSource("let bad = bitcast<f32>(0x7fc00000u + u32(sys.time)); let huge = bitcast<f32>(0x7f800000u + u32(sys.time));\n"
                         "    s.color = vec3<f32>(bad); s.emission = vec3<f32>(huge);\n"
                         "    s.normal = vec3<f32>(bad, 0.0, 1.0); s.roughness = bad; s.metallic = bad; s.occlusion = bad;"));
    const Diff d = differ(plain, b.draw()); // every pixel is held to be finite there
    INFO(d.left);
    CHECK(d.right == 0.0);
    CHECK(d.left < 0.1);
}

TEST_CASE("a version that does not compile leaves the last good one drawing, and with none the render stops",
          "[gpu][shaders][surface-shader]") {
    Bench b;
    b.wear(surfaceSource("s.color = inputs.tint.rgb;"));
    const gpu::ImageF green = b.draw();
    test::LogCapture log;
    b.wear(surfaceSource("s.color = missingThing;"));
    CHECK(b.draw().rgba == green.rgba);
    INFO(log.str());
    CHECK(log.str().find("line 5") != std::string::npos);
    CHECK(log.str().find("missingThing") != std::string::npos);
    CHECK(log.str().find("last good version stays") != std::string::npos);
    Bench fresh;
    fresh.wear(surfaceSource("s.color = missingThing;"));
    const auto refused = fresh.tryDraw();
    REQUIRE_FALSE(refused.has_value());
    INFO(refused.error().message);
    CHECK(refused.error().message.find("surface shader surface_0: line 5") != std::string::npos);
}

TEST_CASE("a live picture draws the model plain until its surface shader is ready", "[gpu][shaders][surface-shader]") {
    Bench b;
    const gpu::ImageF plain = b.draw();
    b.renderer->setCompiledMaterials(rendering::CompiledMaterialsMode::Async);
    b.wear(surfaceSource("s.color = inputs.tint.rgb;"));
    Diff last = differ(plain, b.draw()); // its pipeline lands when events are processed, below
    INFO("first picture: left " << last.left << ", right " << last.right);
    CHECK(last.left < 0.004);
    const auto began = std::chrono::steady_clock::now();
    while (last.leftPixels < 500 && std::chrono::steady_clock::now() - began < std::chrono::seconds(120)) {
        b.ctx->processEvents();
        last = differ(plain, b.draw());
    }
    CHECK(last.leftPixels > 500);
    CHECK(last.right < 0.004);
}

// ---- through the tools, as an agent does it ---------------------------------------------------------------------------

namespace {

struct Host {
    fs::path root;
    std::unique_ptr<api::EngineHost> host;
    std::unique_ptr<api::Session> session;

    explicit Host(const std::string& name, const json& shadersBlock = nullptr, const std::string& file = {},
                  const json& leftMaterial = nullptr) {
        initLog();
        root = testsupport::processTempDir() / ("surface_shader_gpu_" + name);
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root / "shaders");
        root = fs::weakly_canonical(root);
        test::writeTinyGltf(root / "left.gltf", {test::tinyBox("left", "skin", {-2.4f, -1, -1}, {-0.4f, 1, 1})});
        test::writeTinyGltf(root / "right.gltf", {test::tinyBox("right", "skin", {0.4f, -1, -1}, {2.4f, 1, 1})});
        if (!leftMaterial.is_null()) {
            std::ifstream in(root / "left.gltf");
            json model = json::parse(in);
            in.close();
            model["materials"][0].update(leftMaterial);
            if (leftMaterial.contains("extensions")) {
                for (const auto& extension : leftMaterial.at("extensions").items()) {
                    model["extensionsUsed"].push_back(extension.key());
                }
            }
            std::ofstream(root / "left.gltf") << model.dump(1);
        }
        const json scene = json::parse(R"({"format": "avgen-scene", "version": 1, "name": "two",
            "camera": {"mode": 1, "position": [0.0, 1.0, 7.0], "target": [0.0, 0.0, 0.0], "fov": 45.0},
            "environment": {"background": [0.02, 0.02, 0.05]},
            "lights": [{"name": "key", "type": "directional", "direction": [-0.4, -0.6, -0.7], "intensity": 3.0}],
            "nodes": [{"name": "left", "kind": "gltf", "asset": "left.gltf"},
                      {"name": "right", "kind": "gltf", "asset": "right.gltf"}]})");
        std::ofstream(root / "two.scene.json") << scene.dump(1);
        json doc{{"format", "avgen-project"}, {"version", 4},
                 {"assets", {{"scene", {{"kind", "composition"}, {"path", "two.scene.json"}}}}},
                 {"render", {{"width", 320}, {"height", 160}, {"fps", 24}, {"output", "png"}}}};
        if (!shadersBlock.is_null()) {
            doc["shaders"] = shadersBlock;
            std::ofstream(root / "shaders" / "skin.wgsl") << file;
        }
        std::ofstream(root / "two.json") << doc.dump(1);
        api::EngineHostOptions o;
        app::GpuBackendOptions gpuOptions;
        gpuOptions.shaderSearchDirs = {fs::path(AVGEN_SHADER_SOURCE_DIR)};
        gpuOptions.pipelineCache = false;
        o.renderBackend = app::gpuRenderBackendFactory(std::move(gpuOptions));
        o.gpuLockPath = root / "avgen-gpu.lock"; // the suite already runs under the machine's lock
        host = std::make_unique<api::EngineHost>(std::move(o));
        host->bindHostThread();
        api::SessionOptions so;
        so.client = api::ClientInfo{api::ClientKind::Test, "surface-shader-gpu", "1"};
        so.permissions.readRoots = {root};
        so.permissions.writeRoots = {root};
        auto s = api::Session::create(std::move(so), *host);
        REQUIRE(s.has_value());
        session = std::move(*s);
        require("project.open", json{{"path", (root / "two.json").string()}});
    }
    ~Host() {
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
    json waited(const api::CallResult& started) {
        REQUIRE(started.job.has_value());
        const api::CallResult w = session->call("job.wait", json{{"id", *started.job}, {"timeoutMs", 600'000}});
        INFO(w.toWire().dump().substr(0, 3000));
        REQUIRE(w.success);
        return w.result;
    }
    json captured(const std::string& file, const json& more = json::object()) {
        json args{{"frame", 0}, {"fps", 24}, {"width", 320}, {"height", 160}, {"history", "seek"}, {"tier", "realtime"}, {"path", file}};
        args.update(more);
        return waited(require("render.capture", args));
    }
    fs::path capture(const std::string& file) {
        const json done = captured(file);
        INFO(done.dump().substr(0, 2000));
        REQUIRE(done.at("state") == "succeeded");
        return fs::path(done.at("outputs").at(0).at("path").get<std::string>());
    }
};

// The mean colour of a box of the picture, in fractions of it.
glm::dvec3 mean(const fs::path& png, double x0, double x1) {
    auto img = assets::loadImage(png, false);
    REQUIRE(img.has_value());
    const std::size_t channels = img->data.size() / (static_cast<std::size_t>(img->width) * img->height);
    glm::dvec3 sum(0.0);
    double n = 0;
    for (auto y = static_cast<std::uint32_t>(0.45 * img->height); y < static_cast<std::uint32_t>(0.6 * img->height); ++y) {
        for (auto x = static_cast<std::uint32_t>(x0 * img->width); x < static_cast<std::uint32_t>(x1 * img->width); ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * img->width + x) * channels;
            sum += glm::dvec3(img->data[i], img->data[i + 1], img->data[i + 2]) / 255.0;
            ++n;
        }
    }
    return sum / n;
}
// The share of the picture's pixels that differ clearly.
double changed(const fs::path& a, const fs::path& b) {
    auto x = assets::loadImage(a, false);
    auto y = assets::loadImage(b, false);
    REQUIRE(x.has_value());
    REQUIRE(y.has_value());
    REQUIRE(x->data.size() == y->data.size());
    std::size_t n = 0;
    for (std::size_t i = 0; i < x->data.size(); ++i) {
        n += std::abs(static_cast<int>(x->data[i]) - static_cast<int>(y->data[i])) > 3 ? 1 : 0;
    }
    return static_cast<double>(n) / static_cast<double>(x->data.size());
}
void dump(const fs::path& file, const std::string& as) {
    if (const char* dir = std::getenv("AVGEN_SHADER_LAYER_DUMP"); dir != nullptr && *dir != '\0') {
        std::error_code ec;
        fs::create_directories(dir, ec);
        fs::copy_file(file, fs::path(dir) / as, fs::copy_options::overwrite_existing, ec);
    }
}
glm::dvec3 leftOf(const fs::path& png) { return mean(png, 0.28, 0.4); }
glm::dvec3 rightOf(const fs::path& png) { return mean(png, 0.6, 0.72); }

} // namespace

TEST_CASE("an agent checks a surface shader, sees it on the model, adds it and drives its input",
          "[gpu][shader-layer-tool][surface-shader]") {
    Host h("flow");
    const fs::path before = h.capture("renders/before.png");
    const json checked = h.waited(h.require("shader.check", json{{"name", "skin"}, {"node", "left"}, {"width", 320}, {"time", 0.0},
                                                                 {"source", surfaceSource("s.color = inputs.tint.rgb;")}}));
    INFO(checked.dump().substr(0, 3000));
    REQUIRE(checked.at("state") == "succeeded");
    CHECK(checked.at("result").at("shaderCheck").at("passed") == true);
    const fs::path preview = checked.at("outputs").at(0).at("path").get<std::string>();
    CHECK(leftOf(preview).g > 1.5 * leftOf(preview).r);
    CHECK(glm::length(rightOf(preview) - rightOf(before)) < 0.02);
    CHECK(h.host->engine().shaderLayers().size() == 0); // a check changes nothing
    CHECK(glm::length(leftOf(h.capture("renders/still.png")) - leftOf(before)) < 0.01);
    h.require("shader.add", json{{"check", checked.at("id")}});
    const fs::path green = h.capture("renders/green.png");
    CHECK(leftOf(green).g > 1.5 * leftOf(green).r);
    h.require("parameter.set", json{{"path", "shader/skin/tint"}, {"value", {0.8, 0.0, 0.0, 1.0}}});
    const fs::path red = h.capture("renders/red.png");
    CHECK(leftOf(red).r > 1.5 * leftOf(red).g);
    CHECK(glm::length(rightOf(red) - rightOf(before)) < 0.01);
    h.require("shader.set", json{{"name", "skin"}, {"enabled", false}});
    CHECK(glm::length(leftOf(h.capture("renders/off.png")) - leftOf(before)) < 0.01);
}

TEST_CASE("an agent whose surface shader does not compile gets its own line back, and nothing is added",
          "[gpu][shader-layer-tool][surface-shader]") {
    Host h("broken");
    const auto refused = [&](json args, const std::string& why) {
        args["name"] = "skin";
        const auto r = h.session->call("shader.check", args);
        REQUIRE_FALSE(r.success);
        INFO(r.error->message << " | " << r.error->recovery);
        CHECK(r.error->code == ai::ToolErrorCode::InvalidArguments);
        CHECK((r.error->message + r.error->recovery).find(why) != std::string::npos);
    };
    const std::string good = surfaceSource("s.color = inputs.tint.rgb;");
    const std::string picture = "fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> { return vec4<f32>(uv, 0.0, 1.0); }\n";
    refused(json{{"source", good}}, "needs `node`");
    refused(json{{"source", good}, {"node", "left"}, {"stage", "post"}}, "use the stage surface");
    refused(json{{"source", picture}, {"node", "left"}}, "for a surface shader");
    refused(json{{"source", picture}, {"stage", "surface"}}, "defines mainImage");
    refused(json{{"source", surfaceSource("s.roughness = fwidth(p.uv.x);")}, {"node", "left"}}, "p.pixel");
    // Its own function called with the wrong type: line 4 of what it wrote.
    const std::string bad = "fn swirl(x: f32) -> f32 { return x; }\n"
                            "fn surface(p: SurfacePoint, base: Surface) -> Surface {\n"
                            "    var s = base;\n"
                            "    s.roughness = swirl(p.local);\n"
                            "    return s;\n"
                            "}\n";
    const json checked = h.waited(h.require("shader.check", json{{"name", "skin"}, {"source", bad}, {"node", "left"}, {"width", 320}}));
    INFO(checked.dump().substr(0, 3000));
    REQUIRE(checked.at("state") == "failed");
    const json& first = checked.at("result").at("shaderCheck").at("diagnostics").at(0);
    CHECK(first.at("line") == 4);
    CHECK(first.at("column") == 25); // the argument
    CHECK(first.at("where") == "body");
    CHECK(first.at("message").get<std::string>().find("'swirl'") != std::string::npos);
    CHECK(checked.dump().find("zu_") == std::string::npos);
    CHECK(checked.at("outputs").empty());
    CHECK_FALSE(h.session->call("shader.add", json{{"check", checked.at("id")}}).success);
    CHECK(h.host->engine().shaderLayers().size() == 0);
}

TEST_CASE("a render of a project whose surface shader is broken stops with its name and line", "[gpu][shader-layer-tool][surface-shader]") {
    const json block = json::array({{{"name", "skin"}, {"path", "shaders/skin.wgsl"}, {"stage", "surface"}, {"node", "left"}}});
    Host h("render", block, surfaceSource("s.color = missingThing;"));
    const json done = h.captured("renders/broken.png");
    INFO(done.dump().substr(0, 2000));
    CHECK(done.at("state") == "failed");
    CHECK(done.dump().find("surface shader skin: line 5") != std::string::npos);
    CHECK(done.dump().find("missingThing") != std::string::npos);
}

// Draws nothing on the GPU: it is here because the hybrid's tracer is built into this binary only.
TEST_CASE("a hybrid render's list of plain models covers every frame, not only the first", "[surface-shader][pathtrace]") {
    const json block = json::array(
        {{{"name", "one"}, {"path", "shaders/skin.wgsl"}, {"stage", "surface"}, {"node", "left"}},
         {{"name", "two"}, {"path", "shaders/skin.wgsl"}, {"stage", "surface"}, {"node", "right"}, {"enabled", false}}});
    Host h("traced", block, surfaceSource("s.color = vec3f(1.0, 0.0, 0.0);"));
    app::PathTraceSettings project;
    project.samplesPerPixel = 1;
    project.maxDepth = 1;
    auto settings = app::hybridTraceSettings(project, 16, 8);
    REQUIRE(settings.has_value());
    app::HybridFrameTracer tracer(*settings, false);
    CHECK(tracer.drawnPlain().empty());
    std::uint64_t frame = 0;
    const auto trace = [&] {
        h.host->engine().update(FrameTime{static_cast<double>(frame) / 30.0, 1.0 / 30.0, frame});
        ++frame;
        REQUIRE(tracer.trace(h.host->engine(), 0.0).has_value());
    };
    trace();
    REQUIRE(tracer.drawnPlain() == std::vector<std::string>{"left/left (skin)"});
    h.require("shader.set", json{{"name", "one"}, {"enabled", false}});
    h.require("shader.set", json{{"name", "two"}, {"enabled", true}});
    trace();
    trace(); // the same model again is one entry
    CHECK(tracer.drawnPlain() == std::vector<std::string>{"left/left (skin)", "right/right (skin)"});
}

TEST_CASE("a hybrid picture shows a glass model that wears a surface shader, in its own material",
          "[gpu][surface-shader][surface-hybrid-glass]") {
    const json glass{{"pbrMetallicRoughness", {{"baseColorFactor", {0.9, 0.05, 0.05, 1.0}}, {"metallicFactor", 0.0}, {"roughnessFactor", 0.8}}},
                     {"extensions", {{"KHR_materials_transmission", {{"transmissionFactor", 0.3}}}}}};
    const json block = json::array({{{"name", "skin"}, {"path", "shaders/skin.wgsl"}, {"stage", "surface"}, {"node", "left"}}});
    Host h("hybrid_glass", block, surfaceSource("s.color = inputs.tint.rgb;"), glass); // green
    const json done = h.captured("renders/hybrid.png", json{{"renderer", "hybrid"},
                                                            {"pathtrace", {{"samples", 16}, {"bounces", 2}, {"threads", 4}}}});
    INFO(done.dump().substr(0, 3000));
    REQUIRE(done.at("state") == "succeeded");
    CHECK(done.at("result").at("trace").at("drawnPlain") == json::array({"left/left (skin)"}));
    const fs::path picture = done.at("outputs").at(0).at("path").get<std::string>();
    dump(picture, "hybrid-glass.png");
    const glm::dvec3 left = leftOf(picture);
    INFO("left " << left.r << " " << left.g << " " << left.b);
    CHECK(left.r > 0.15); // the background is 0.02 0.02 0.05: a model that is missing shows that
    CHECK(left.r > 2.0 * left.g);
    CHECK(left.r > 2.0 * left.b);
}

TEST_CASE("the skill's surface examples compile and draw", "[gpu][shader-layer-tool][surface-shader][skills]") {
    Host h("skill");
    std::ifstream in(fs::path(AVGEN_SOURCE_DIR) / "resources/studio-plugin/skills/shader-layers/SKILL.md");
    REQUIRE(in.good());
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const fs::path before = h.capture("renders/before.png");
    const std::regex block("```wgsl\\n([\\s\\S]*?)```");
    int n = 0;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), block); it != std::sregex_iterator(); ++it) {
        const std::string source = (*it)[1].str();
        if (source.find("fn surface(") == std::string::npos) {
            continue;
        }
        ++n;
        const json checked = h.waited(h.require("shader.check", json{{"name", fmt::format("example{}", n)}, {"source", source},
                                                                     {"node", "left"}, {"width", 320}, {"time", 0.0}}));
        INFO(checked.dump().substr(0, 3000));
        REQUIRE(checked.at("state") == "succeeded");
        const fs::path preview = checked.at("outputs").at(0).at("path").get<std::string>();
        dump(preview, fmt::format("surface-example-{}.png", n));
        dump(before, "surface-example-before.png");
        CHECK(changed(preview, before) > 0.01);
    }
    CHECK(n >= 1);
}

// ---- what one costs (run alone, on a quiet machine): avgen_render_tests "[surface-cost]" -----------------------------
//
// Hidden, and without the tags the suites select by. Each prints its numbers; none holds a limit.

namespace {

std::string ringsSource() {
    std::ifstream in(fs::path(AVGEN_SOURCE_DIR) / "resources/studio-plugin/skills/shader-layers/SKILL.md");
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::size_t at = text.find("fn surface(p: SurfacePoint, base: Surface) -> Surface {");
    const std::size_t from = text.rfind("```wgsl\n", at) + 8;
    REQUIRE(at != std::string::npos);
    return text.substr(from, text.find("```", from) - from);
}

double middleOf(std::vector<double> v, double where = 0.5) {
    std::ranges::sort(v);
    return v.empty() ? -1.0 : v[std::min(v.size() - 1, static_cast<std::size_t>(where * static_cast<double>(v.size())))];
}

double secondsSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
}

} // namespace

TEST_CASE("what a surface shader adds to a frame at 1920x1080", "[.perf][surface-cost][surface-cost-frame]") {
    Bench b;
    b.scene.entities[1].visible = false;
    b.scene.entities[0].transform.position = {0.0f, 0.0f, 0.0f};
    const auto time = [&] {
        const FrameTime t{};
        b.layers.update(t, shaders::StdUniforms{});
        const rendering::ShaderFrameInputs inputs{&b.layers, nullptr};
        REQUIRE(b.renderer->renderToImageFloat(b.scene, t, 1920, 1080, &inputs).has_value());
        return b.renderer->stats().gpuFrameMs;
    };
    const std::string base = surfaceSource("return base;");
    const std::string rings = ringsSource();
    for (const auto& [size, distance] : {std::pair{"fills the picture", 1.15f}, std::pair{"small (about 1.5% of it)", 13.0f}}) {
        b.scene.camera.position = {0.0f, 0.0f, distance};
        std::vector<double> plain;
        std::vector<double> asBase;
        std::vector<double> asRings;
        for (int round = 0; round < 4; ++round) { // in turn, so a drift of the machine is in all three
            for (auto* arm : {&plain, &asBase, &asRings}) {
                if (arm == &plain) {
                    b.takeOff();
                } else {
                    b.wear(arm == &asBase ? base : rings);
                }
                for (int i = 0; i < 28; ++i) {
                    const double ms = time();
                    if (i >= 8 && ms > 0.0) { // the timer answers some frames late
                        arm->push_back(ms);
                    }
                }
            }
        }
        const double from = middleOf(plain);
        for (const auto& [name, arm] : {std::pair{"its own material", &plain}, std::pair{"returns its base", &asBase},
                                        std::pair{"the skill's rings", &asRings}}) {
            fmt::print("COST {} | {}: {:.3f} ms GPU (10% {:.3f}, 90% {:.3f}, {} frames), {:+.3f} ms\n", size, name, middleOf(*arm),
                       middleOf(*arm, 0.1), middleOf(*arm, 0.9), arm->size(), middleOf(*arm) - from);
        }
        CHECK(!plain.empty());
    }
    CHECK(b.ctx->errorCount() == 0);
}

TEST_CASE("what a surface shader takes to compile and to keep", "[.perf][surface-cost][surface-cost-compile]") {
    Bench b;
    static_cast<void>(b.draw());
    // A number of this run in each source, or the system's own shader cache answers for an earlier run.
    const auto run = static_cast<double>(std::chrono::system_clock::now().time_since_epoch().count() % 1'000'000'007);
    std::vector<fs::path> files;
    const auto wearMore = [&](int count) {
        for (int i = 0; i < count; ++i) {
            const fs::path path = testsupport::processTempDir() / fmt::format("cost_{}.wgsl", files.size());
            std::ofstream(path) << surfaceSource(fmt::format("s.color = base.color * (0.5 + 0.5 * sin(p.local.x * {:.3f} + {:.1f}));",
                                                             run, static_cast<double>(files.size()) + 1.0));
            files.push_back(path);
            const auto added = b.layers.add(path, shaders::LayerStage::Surface);
            REQUIRE(added.has_value());
            auto& e = b.scene.addEntity(fmt::format("worn{}", files.size()), b.scene.entities[0].mesh);
            e.transform.position = {static_cast<float>(files.size()) - 5.0f, 2.0f, 0.0f};
            e.surfaceShader = *added;
        }
        const auto before = core::processMemory().footprint;
        const auto began = std::chrono::steady_clock::now();
        static_cast<void>(b.draw()); // waits for every pipeline
        const double took = secondsSince(began);
        for (int i = 0; i < 8; ++i) {
            static_cast<void>(b.draw());
        }
        fmt::print("COMPILE {} more, {} in all: {:.2f} s, memory {:+.1f} MB\n", count, files.size(), took,
                   (static_cast<double>(core::processMemory().footprint) - static_cast<double>(before)) / 1e6);
        return took;
    };
    const auto began = std::chrono::steady_clock::now();
    const double one = wearMore(1);
    if (one * 3.5 < 90.0) { // the driver compiles two at a time
        wearMore(7);
    }
    while (files.size() < 8 && secondsSince(began) < 100.0) {
        wearMore(1);
    }
    // The same eight again on a new device: what the system's cache leaves.
    Bench again;
    static_cast<void>(again.draw());
    for (std::size_t i = 0; i < files.size(); ++i) {
        const auto added = again.layers.add(files[i], shaders::LayerStage::Surface);
        REQUIRE(added.has_value());
        again.scene.addEntity(fmt::format("worn{}", i), again.scene.entities[0].mesh).surfaceShader = *added;
    }
    const auto warm = std::chrono::steady_clock::now();
    static_cast<void>(again.draw());
    fmt::print("COMPILE the same {} on a new device: {:.2f} s\n", files.size(), secondsSince(warm));
    CHECK(b.ctx->errorCount() == 0);
}
