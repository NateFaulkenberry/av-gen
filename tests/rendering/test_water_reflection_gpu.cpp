// What water returns of the sky, and how it meets its edge (ADR-3198).
//
// A flat sheet lies over a black bed under a procedural sky, with no lights, so every bit of colour on it is the thing
// under test. Each case draws the shader and a copy with that one change taken back out.

#include "support/water_bench.hpp"
#include "support/water_shader_variant.hpp"

#include "gpu/readback.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::testsupport;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kWide = 320;
constexpr std::uint32_t kHigh = 200;

struct Look {
    scene::WaterSettings water;
    glm::vec3 ground{0.0f};
    glm::vec3 horizon{0.2f, 0.25f, 0.3f};
    float depth = 0.8f; // metres of water over the bed
    glm::vec3 eye{0.0f, 1.6f, 6.0f};
    glm::vec3 target{0.0f, 0.0f, 0.0f};
    bool posts = false; // three lit posts standing beyond the middle of the sheet
};

scene::WaterSettings mirror() {
    scene::WaterSettings w;
    w.shallowColor = glm::vec3(0.0f);
    w.deepColor = glm::vec3(0.0f);
    w.maxOpacity = 1.0f;
    w.edgeFade = 0.01f;
    w.fresnel = 0.3f;
    w.reflection = 1.0f;
    w.reflectionTint = glm::vec3(1.0f);
    w.specular = 0.0f;
    w.roughness = 0.02f;
    w.ripple = 1.2f;
    w.rippleScale = 0.6f;
    w.foam = 0.0f;
    w.refraction = 0.0f;
    return w;
}

struct Arm {
    std::unique_ptr<gpu::ShaderLibrary> shaders;
    std::unique_ptr<rendering::SceneRenderer> renderer;
};

struct Bench {
    std::unique_ptr<gpu::Context> ctx = makeWaterContext();

    Arm arm(std::vector<fs::path> dirs = {}) {
        dirs.push_back(waterShaderDir());
        Arm a;
        a.shaders = std::make_unique<gpu::ShaderLibrary>(*ctx, dirs);
        a.renderer = std::make_unique<rendering::SceneRenderer>(*ctx, *a.shaders);
        REQUIRE(a.renderer->init().has_value());
        a.renderer->setPassToggles(waterQuantitativeToggles());
        return a;
    }

    gpu::ImageF render(Arm& a, const Look& look, double seconds) {
        scene::Scene s;
        s.environment.backgroundColor = glm::vec3(0.0f);
        s.environment.sky.enabled = true;
        s.environment.sky.useKeyLight = false;
        s.environment.sky.sunIntensity = 0.0f;
        s.environment.sky.groundColor = look.ground;
        s.environment.sky.horizonColor = look.horizon;
        s.environment.sky.zenithColor = {0.05f, 0.08f, 0.2f};
        s.camera.position = look.eye;
        s.camera.target = look.target;
        s.camera.farPlane = 200.0f;
        scene::Entity& bed = s.addEntity("bed", s.addMesh(scene::makePlane(40.0f, 4)));
        bed.transform.position = {0.0f, -look.depth, 0.0f};
        bed.material.baseColor = glm::vec3(0.0f);
        bed.material.roughness = 1.0f;
        scene::Entity& sheet = s.addEntity("sheet", s.addMesh(scene::makePlane(39.0f, 4)));
        sheet.style = scene::MeshStyle::Water;
        sheet.material.program = "sheet";
        sheet.material.doubleSided = true;
        s.waters.push_back({"sheet", look.water, 0.5f});
        if (look.posts) {
            const scene::MeshId post = s.addMesh(scene::makeCube(0.5f));
            for (int i = 0; i < 3; ++i) {
                scene::Entity& e = s.addEntity("post" + std::to_string(i), post);
                e.transform.position = {static_cast<float>(i - 1) * 2.2f, 1.2f, -3.0f};
                e.transform.scale = {0.5f, 2.0f, 0.5f};
                e.material.baseColor = glm::vec3(0.0f);
                e.material.emissiveColor = glm::vec3(1.0f);
                e.material.emissiveIntensity = 1.0f;
            }
        }
        FrameTime time{};
        time.renderTime = seconds;
        time.deltaTime = 1.0 / 60.0;
        a.renderer->resetTemporalHistory();
        auto image = a.renderer->renderToImageFloat(s, time, kWide, kHigh);
        REQUIRE(image.has_value());
        return std::move(*image);
    }
};

// The mean luminance difference over the lower half of the frame, which is all water.
double waterDifference(const gpu::ImageF& a, const gpu::ImageF& b) {
    const std::vector<float> la = luminance(a), lb = luminance(b);
    double sum = 0.0;
    std::size_t n = 0;
    for (std::size_t i = la.size() / 2; i < la.size(); ++i, ++n) {
        sum += std::abs(static_cast<double>(la[i]) - lb[i]);
    }
    return sum / static_cast<double>(n);
}

} // namespace

TEST_CASE("rippled water does not return the colour of the ground below the horizon", "[gpu][renderer][water][water-reflection]") {
    const fs::path oldDir = writeWaterShaderVariant(
        "ground-in-ripples", replaceOnce(readWaterShaderSource(), "mix(r.y, abs(r.y), level)", "r.y"));
    Bench bench;
    Arm live = bench.arm();
    Arm before = bench.arm({oldDir});
    Look black;
    black.water = mirror();
    Look brown = black;
    brown.ground = {0.2f, 0.1f, 0.3f}; // no brighter than the horizon, or the sky would dim it (ADR-3144)
    for (const double t : {2.0, 7.3}) {
        INFO("t " << t);
        const double now = waterDifference(bench.render(live, black, t), bench.render(live, brown, t));
        const double then = waterDifference(bench.render(before, black, t), bench.render(before, brown, t));
        INFO("the ground's colour in the water: " << now << ", and with the ray left pointing down " << then);
        CHECK(then > 1e-3); // the control: the ripples do tilt rays below the horizon here
        CHECK(now < 0.05 * then);
    }
    CHECK(bench.ctx->errorCount() == 0);
}

TEST_CASE("the mirrored ray leaves flat water, the eye under it and the march alone", "[gpu][renderer][water][water-reflection]") {
    const fs::path oldDir = writeWaterShaderVariant(
        "ground-in-ripples-2", replaceOnce(readWaterShaderSource(), "mix(r.y, abs(r.y), level)", "r.y"));
    Bench bench;
    Arm live = bench.arm();
    Arm before = bench.arm({oldDir});
    Look look;
    look.water = mirror();
    look.ground = {0.2f, 0.1f, 0.3f};
    Look flat = look;
    flat.water.ripple = 0.0f;
    CHECK(waterDifference(bench.render(live, flat, 2.0), bench.render(before, flat, 2.0)) < 1e-6);
    Look under = look;
    under.depth = 6.0f;
    under.eye = {0.0f, -2.0f, 6.0f};
    under.target = {0.0f, 0.5f, 0.0f};
    CHECK(waterDifference(bench.render(live, under, 2.0), bench.render(before, under, 2.0)) < 1e-6);
    CHECK(waterDifference(bench.render(live, look, 2.0), bench.render(before, look, 2.0)) > 1e-4); // the control
    // The march is handed the true ray, whichever way the sky is looked up.
    CHECK(readWaterShaderSource().find("let rr = reflect(-v, nk);") != std::string::npos);
}

TEST_CASE("one reflected ray per pixel draws no dither", "[gpu][renderer][water][water-reflection][dither]") {
    const fs::path oldDir = writeWaterShaderVariant(
        "one-ray-dither", replaceOnce(readWaterShaderSource(), "let lone = rays == 1u;", "let lone = false;"));
    Bench bench;
    Arm live = bench.arm();
    Arm before = bench.arm({oldDir});
    // Three lit posts beyond a flat sheet that spreads its reflections along the view, so a pixel's ray matters.
    Look look;
    look.water = mirror();
    look.water.ripple = 0.0f;
    look.water.reflection = 0.0f; // the sky says nothing; the posts are all there is
    look.water.ssr = 1.0f;
    look.water.ssrDistance = 40.0f;
    look.water.ssrBlur = 0.0f;
    look.water.streak = 0.5f;
    look.posts = true;
    // How far each pixel is from the mean of its four neighbours, over the water, per unit of light there.
    const auto speckle = [&](Arm& a, float rays) {
        look.water.reflectionRays = rays;
        const std::vector<float> l = luminance(bench.render(a, look, 2.0));
        double rough = 0.0;
        double light = 0.0;
        for (std::uint32_t y = kHigh * 6 / 10; y + 1 < kHigh; ++y) {
            for (std::uint32_t x = 1; x + 1 < kWide; ++x) {
                const std::size_t i = static_cast<std::size_t>(y) * kWide + x;
                rough += std::abs(l[i] - 0.25 * (static_cast<double>(l[i - 1]) + l[i + 1] + l[i - kWide] + l[i + kWide]));
                light += l[i];
            }
        }
        REQUIRE(light > 1.0); // the posts are in the water
        return rough / light;
    };
    const double now = speckle(live, 1.0f), then = speckle(before, 1.0f);
    INFO("speckle " << now << ", with a start of its own per pixel " << then);
    CHECK(then > 0.05); // the control: the pattern is there to be removed
    CHECK(now < 0.5 * then);
    // Several rays still share the work out between pixels, as before.
    CHECK(speckle(live, 8.0f) == speckle(before, 8.0f));
}
