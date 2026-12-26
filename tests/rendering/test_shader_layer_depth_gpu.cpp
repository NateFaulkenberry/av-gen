// ADR-3330: what a shader layer with "DEPTH" reads. The layer writes its answers as colour, and each is held against the
// CPU's: a ray through the pixel's centre against the ground (y = 0) and a cube standing on it. The post chain is off, so the
// picture read back is what the layer returned (half floats: about one part in a thousand).
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "params/parameter_set.hpp"
#include "rendering/scene_renderer.hpp"
#include "rendering/shader_probe.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/scene.hpp"
#include "shaders/shader_layers.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>

using namespace avgen;

namespace {

constexpr std::uint32_t kW = 96;
constexpr std::uint32_t kH = 64;

std::unique_ptr<gpu::Context> makeContext() {
    static bool logInit = false;
    if (!logInit) {
        log::init(log::Level::Warn);
        logInit = true;
    }
    auto ctx = gpu::Context::create(gpu::ContextDesc{});
    if (!ctx) {
        SKIP("no GPU adapter available: " << ctx.error().message);
    }
    return std::move(*ctx);
}

std::string layerSource(const std::string& expression, const std::string& header = "\"DEPTH\": true") {
    return "/*{ " + header + " }*/\nfn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {\n    " + expression + "\n}\n";
}

// distance, height and sky in one picture
const std::string kAnswers =
    layerSource("return vec4<f32>(min(sceneDistance(uv), 60000.0), scenePosition(uv).y, select(0.0, 1.0, sceneIsSky(uv)), 1.0);");

scene::Scene makeScene(glm::vec3 origin = glm::vec3(0.0f)) {
    scene::Scene s;
    s.environment.backgroundColor = {0.1f, 0.1f, 0.1f};
    s.addEntity("ground", s.addMesh(scene::makePlane(40.0f, 1))).transform.position = origin;
    s.addEntity("cube", s.addMesh(scene::makeCube(1.0f))).transform.position = origin + glm::vec3(0.0f, 1.0f, 0.0f);
    s.camera.position = origin + glm::vec3(3.0f, 2.5f, 7.0f);
    s.camera.target = origin + glm::vec3(0.0f, 1.2f, 0.0f);
    return s;
}

struct Expected {
    bool sky = true;
    bool cube = false;
    double distance = 0.0;
    glm::dvec3 position{0.0};
};

Expected expectAt(const scene::Scene& s, glm::vec3 origin, double u, double v, double aspect) {
    const glm::dvec3 eye(s.camera.position);
    const glm::dvec3 fwd = glm::normalize(glm::dvec3(s.camera.target) - eye);
    const glm::dvec3 right = glm::normalize(glm::cross(fwd, glm::dvec3(s.camera.up)));
    const glm::dvec3 up = glm::cross(right, fwd);
    const double t = std::tan(static_cast<double>(s.camera.effectiveFovY()) * 0.5);
    const glm::dvec3 dir = glm::normalize(fwd + right * ((u * 2.0 - 1.0) * t * aspect) + up * ((1.0 - v * 2.0) * t));
    const glm::dvec3 from = eye - glm::dvec3(origin);
    double best = 1e30;
    Expected e;
    if (dir.y < 0.0) {
        const double d = -from.y / dir.y;
        const glm::dvec3 p = from + dir * d;
        if (std::abs(p.x) <= 40.0 && std::abs(p.z) <= 40.0) {
            best = d;
        }
    }
    double enter = 0.0;
    double leave = 1e30;
    for (int a = 0; a < 3; ++a) {
        const double lo = a == 1 ? 0.0 : -1.0;
        const double hi = a == 1 ? 2.0 : 1.0;
        const double t0 = (lo - from[a]) / dir[a];
        const double t1 = (hi - from[a]) / dir[a];
        enter = std::max(enter, std::min(t0, t1));
        leave = std::min(leave, std::max(t0, t1));
    }
    if (enter < leave && enter < best) {
        best = enter;
        e.cube = true;
    }
    if (best < 1e29) {
        e.sky = false;
        e.distance = best;
        e.position = glm::dvec3(origin) + from + dir * best;
    }
    return e;
}

struct Rig {
    std::unique_ptr<gpu::Context> ctx = makeContext();
    gpu::ShaderLibrary library{*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)}};
    rendering::SceneRenderer renderer{*ctx, library};
    params::ParameterSet params;
    shaders::ShaderLayerSet layers{params, 0.0};
    int serial = 0;

    Rig() {
        rendering::SceneRenderer::PassToggles toggles;
        toggles.post = false;
        toggles.ao = false;
        renderer.setPassToggles(toggles);
        REQUIRE(renderer.init().has_value());
    }
    void set(const std::string& source, shaders::LayerStage stage) {
        while (!layers.layers().empty()) {
            layers.remove(layers.layers().front()->id);
        }
        const auto path = testsupport::processTempDir() / ("depth_layer_" + std::to_string(serial++) + ".wgsl");
        std::ofstream(path) << source;
        const auto id = layers.add(path, stage);
        REQUIRE(id.has_value());
    }
    gpu::ImageF draw(const scene::Scene& s) {
        const FrameTime time{};
        layers.update(time, shaders::StdUniforms{});
        const rendering::ShaderFrameInputs inputs{&layers, nullptr};
        auto image = renderer.renderToImageFloat(s, time, kW, kH, &inputs);
        REQUIRE(image.has_value());
        CHECK(ctx->errorCount() == 0);
        return std::move(*image);
    }
};

struct Tally {
    int cube = 0;
    int ground = 0;
    int sky = 0;
    int wrong = 0;    // answers that no surface near the pixel gives
    double worst = 0; // the relative error of the rest
};

// Every pixel against the ray through its centre. A pixel on an edge may belong to either surface that meets there, so it is
// held to one of the answers half a pixel round it -- which an averaged depth is not.
Tally compare(const gpu::ImageF& image, const scene::Scene& s, glm::vec3 origin = glm::vec3(0.0f), double off = 0.3) {
    Tally t;
    for (std::uint32_t y = 0; y < image.height; ++y) {
        for (std::uint32_t x = 0; x < image.width; ++x) {
            const float* px = image.pixel(x, y);
            double error = 1e30;
            for (const double dx : {0.5, 0.5 - off, 0.5 + off}) {
                for (const double dy : {0.5, 0.5 - off, 0.5 + off}) {
                    const Expected e = expectAt(s, origin, (x + dx) / image.width, (y + dy) / image.height,
                                                static_cast<double>(image.width) / image.height);
                    if (dx == 0.5 && dy == 0.5) {
                        ++(e.sky ? t.sky : e.cube ? t.cube : t.ground);
                    }
                    const bool sky = px[2] > 0.5f;
                    if (sky != e.sky) {
                        continue;
                    }
                    error = std::min(error, sky ? 0.0 : std::abs(px[0] - e.distance) / e.distance);
                    if (dx == 0.5 && dy == 0.5 && error < 0.004) {
                        break;
                    }
                }
            }
            // A grazing ground changes a lot within one pixel; the centre's answer is exact there and was taken first.
            if (error > 0.02) {
                ++t.wrong;
            } else {
                t.worst = std::max(t.worst, error);
            }
        }
    }
    return t;
}

} // namespace

TEST_CASE("a layer reads the distance and the world position of what the camera sees, with a prepass and without",
          "[gpu][shaders][adr3330]") {
    Rig rig;
    for (const auto stage : {shaders::LayerStage::Post, shaders::LayerStage::Late}) {
        rig.set(kAnswers, stage);
        scene::Scene s = makeScene();
        const gpu::ImageF without = rig.draw(s);
        const Tally t = compare(without, s);
        INFO("stage " << shaders::layerStageName(stage) << ": worst " << t.worst << ", wrong " << t.wrong);
        REQUIRE(t.cube > 200);
        REQUIRE(t.ground > 1000);
        REQUIRE(t.sky > 500);
        CHECK(t.wrong == 0);
        s.environment.depthPrepass = true;
        const gpu::ImageF with = rig.draw(s);
        CHECK(with.rgba == without.rgba);
    }
}

TEST_CASE("the position holds kilometres from the origin", "[gpu][shaders][adr3330]") {
    Rig rig;
    const glm::vec3 origin(5200.0f, 0.0f, -4700.0f);
    // The offset from the cube's foot, so half floats can carry it.
    rig.set(layerSource("if (sceneIsSky(uv)) { return vec4<f32>(0.0, 0.0, 0.0, 1.0); }\n"
                        "    return vec4<f32>(scenePosition(uv) - vec3<f32>(5200.0, 0.0, -4700.0), 1.0);"),
            shaders::LayerStage::Post);
    scene::Scene s = makeScene(origin);
    s.camera.farPlane = 1.0e5f;
    const gpu::ImageF image = rig.draw(s);
    double worst = 0.0;
    int n = 0;
    for (std::uint32_t y = 0; y < kH; ++y) {
        for (std::uint32_t x = 0; x < kW; ++x) {
            const auto at = [&](double dx, double dy) {
                return expectAt(s, origin, (x + dx) / kW, (y + dy) / kH, static_cast<double>(kW) / kH);
            };
            const Expected e = at(0.5, 0.5);
            if (e.sky || e.distance > 20.0 || at(0.0, 0.0).cube != e.cube || at(1.0, 0.0).cube != e.cube ||
                at(0.0, 1.0).cube != e.cube || at(1.0, 1.0).cube != e.cube) {
                continue; // an edge, or ground so far that a pixel spans metres
            }
            const float* px = image.pixel(x, y);
            worst = std::max(worst, glm::length(glm::dvec3(px[0], px[1], px[2]) + glm::dvec3(origin) - e.position) / e.distance);
            ++n;
        }
    }
    INFO("worst " << worst * 100.0 << "% of the distance, over " << n << " pixels");
    REQUIRE(n > 1000);
    // The rasteriser's own depth is good to within 1% this far out (ADR-1870's test); the position adds nothing to that.
    CHECK(worst < 0.01);
}

TEST_CASE("distances do not depend on the resolution, and a half-size pass reads the same places", "[gpu][shaders][adr3330]") {
    Rig rig;
    const scene::Scene s = makeScene();
    rig.set(kAnswers, shaders::LayerStage::Post);
    for (const float scale : {0.5f, 2.0f}) {
        rendering::QualitySettings q = rig.renderer.qualitySettings();
        q.renderScale = scale;
        rig.renderer.setQualitySettings(q);
        const gpu::ImageF image = rig.draw(s);
        REQUIRE(image.width == static_cast<std::uint32_t>(kW * scale));
        const Tally t = compare(image, s);
        INFO("scale " << scale << ": worst " << t.worst << ", wrong " << t.wrong);
        CHECK(t.wrong == 0);
    }
    rendering::QualitySettings q = rig.renderer.qualitySettings();
    q.renderScale = 1.0f;
    rig.renderer.setQualitySettings(q);
    // The first pass writes at half size; the second shows it without filtering.
    rig.set(layerSource("if (sys.passIndex < 0.5) {\n"
                        "        return vec4<f32>(min(sceneDistance(uv), 60000.0), 0.0, select(0.0, 1.0, sceneIsSky(uv)), 1.0);\n    }\n"
                        "    return textureLoad(small, vec2<i32>(fragCoord * 0.5), 0);",
                        "\"DEPTH\": true, \"PASSES\": [{\"TARGET\": \"small\", \"FLOAT\": true, \"WIDTH\": \"$WIDTH/2\", "
                        "\"HEIGHT\": \"$HEIGHT/2\"}, {}]"),
            shaders::LayerStage::Post);
    const gpu::ImageF image = rig.draw(s);
    gpu::ImageF small;
    small.width = kW / 2;
    small.height = kH / 2;
    for (std::uint32_t y = 0; y < small.height; ++y) {
        for (std::uint32_t x = 0; x < small.width; ++x) {
            small.rgba.insert(small.rgba.end(), image.pixel(x * 2, y * 2), image.pixel(x * 2, y * 2) + 4);
        }
    }
    // A half-size pixel's centre is the corner of four full-size ones, and the depth is one of theirs, unmixed.
    const Tally t = compare(small, s, glm::vec3(0.0f), 0.25);
    INFO("half-size pass: worst " << t.worst << ", wrong " << t.wrong);
    CHECK(t.wrong == 0);
}

TEST_CASE("sceneHidden says what the cube covers, and a point on a surface is not covered by it", "[gpu][shaders][adr3330]") {
    Rig rig;
    const scene::Scene s = makeScene();
    const auto hidden = [&](const std::string& world) {
        rig.set(layerSource("return vec4<f32>(sceneHidden(vec3<f32>(" + world + "), 0.02), 0.0, 0.0, 1.0);"), shaders::LayerStage::Post);
        return rig.draw(s).pixel(kW / 2, kH / 2)[0];
    };
    const glm::vec3 eye = s.camera.position;
    const glm::vec3 through = glm::vec3(0.0f, 1.0f, 0.0f);
    const glm::vec3 behind = eye + (through - eye) * 1.6f; // past the cube, on the line through its middle
    CHECK(hidden(fmt::format("{}, {}, {}", behind.x, behind.y, behind.z)) > 0.99f);
    CHECK(hidden("0.0, 1.0, 0.0") > 0.99f);  // its middle
    CHECK(hidden("0.3, 2.0, 0.3") < 0.01f);  // on its top face, seen almost edge-on
    CHECK(hidden("2.5, 0.0, 2.0") < 0.01f);  // on the ground beside it
    CHECK(hidden("1.5, 1.5, 3.0") < 0.01f);  // in the air in front
    CHECK(hidden("0.0, 9.0, -30.0") < 0.01f); // before the sky
    const glm::vec3 back = eye * 2.0f;
    CHECK(hidden(fmt::format("{}, {}, {}", back.x, back.y, back.z)) > 0.99f); // behind the camera
}

TEST_CASE("a background layer that reads depth sees sky everywhere", "[gpu][shaders][adr3330]") {
    Rig rig;
    scene::Scene s = makeScene();
    s.entities.clear();
    rig.set(kAnswers, shaders::LayerStage::Background);
    const gpu::ImageF image = rig.draw(s);
    for (std::uint32_t y = 0; y < kH; y += 7) {
        for (std::uint32_t x = 0; x < kW; x += 7) {
            CHECK(image.pixel(x, y)[2] > 0.99f);
        }
    }
}

TEST_CASE("the probe draws a depth layer against a depth picture and reports what the reads cost", "[gpu][shaders][adr3330]") {
    Rig rig;
    const auto probe = [&](const std::string& source) {
        rig.set(source, shaders::LayerStage::Post);
        return rendering::probeShaderLayer(*rig.ctx, rig.library, *rig.layers.layers().front());
    };
    const auto with = probe(kAnswers);
    INFO(with.toJson().dump());
    CHECK(with.passed);
    CHECK(with.readsDepth);
    CHECK(with.toJson().contains("estimatedDepthMsAt1080p"));
    CHECK(with.estimatedDepthMsAt1080p >= 0.0);
    CHECK(with.estimatedDepthMsAt1080p <= with.estimatedMsAt1080p);
    const auto without = probe(layerSource("return vec4<f32>(uv, 0.0, 1.0);", "\"DESCRIPTION\": \"plain\""));
    CHECK(without.passed);
    CHECK_FALSE(without.toJson().contains("estimatedDepthMsAt1080p"));
    // 1024 reads a pixel cost more than any noise, and the reads are what is counted.
    const auto heavy = probe(layerSource("var sum = 0.0;\n    for (var i = 0; i < 32; i++) {\n        for (var j = 0; j < 32; j++) {\n"
                                         "            sum += sceneDistance(fract(uv + vec2<f32>(f32(i), f32(j)) * 0.031));\n"
                                         "        }\n    }\n    return vec4<f32>(sum * 0.0001);"));
    INFO(heavy.toJson().dump());
    CHECK(heavy.estimatedMsAt1080p > with.estimatedMsAt1080p);
    CHECK(rig.ctx->errorCount() == 0);
}
