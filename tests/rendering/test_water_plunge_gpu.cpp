// What a falls does where it lands (ADR-3199): the boil and rings on the water there, and the spray over it.

#include "support/water_bench.hpp"
#include "support/water_shader_variant.hpp"

#include "gpu/readback.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::testsupport;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kWide = 480;
constexpr std::uint32_t kHigh = 270;

// A curtain 2 m wide and `drop` tall landing on a dark pool, seen from the pool. The curtain is its own surface.
struct Look {
    float splash = 1.0f;
    float drop = 2.0f;
    glm::vec3 foam{0.9f, 0.9f, 0.9f};
    glm::vec3 eye{0.0f, 1.2f, 6.0f};
    glm::vec3 target{0.0f, 0.4f, 0.0f};
};

scene::Scene fallsScene(const Look& look) {
    scene::Scene s;
    s.environment.backgroundColor = glm::vec3(0.0f);
    s.camera.position = look.eye;
    s.camera.target = look.target;
    s.camera.farPlane = 200.0f;
    scene::Entity& bed = s.addEntity("bed", s.addMesh(scene::makePlane(20.0f, 4)));
    bed.transform.position = {0.0f, -1.0f, 0.0f};
    bed.material.baseColor = glm::vec3(0.0f);
    bed.material.roughness = 1.0f;

    scene::WaterSettings pool;
    pool.shallowColor = glm::vec3(0.002f);
    pool.deepColor = glm::vec3(0.002f);
    pool.maxOpacity = 1.0f;
    pool.reflection = 0.0f;
    pool.fresnel = 0.0f;
    pool.specular = 0.0f;
    pool.foam = 0.0f;
    pool.foamColor = {0.0f, 0.0f, 1.0f}; // blue: not the colour the splash should be
    pool.ripple = 0.0f;
    scene::Entity& pond = s.addEntity("pond", s.addMesh(scene::makePlane(10.0f, 2)));
    pond.style = scene::MeshStyle::Water;
    pond.material.program = "pond";
    pond.material.doubleSided = true;
    s.waters.push_back({"pond", pool, 0.05f});

    scene::MeshData sheet;
    const glm::vec3 lane(0.0f, 1.0f, 1.0f);
    for (const glm::vec3 p : {glm::vec3(-1, look.drop, 0), glm::vec3(1, look.drop, 0), glm::vec3(-1, -0.3f, 0),
                              glm::vec3(1, -0.3f, 0)}) {
        sheet.vertices.push_back({p, lane, {0.0f, 0.0f}});
    }
    sheet.indices = {0, 2, 1, 1, 2, 3};
    scene::WaterSettings falling = pool;
    falling.foamColor = look.foam;
    falling.splash = look.splash;
    falling.flow = 0.6f;
    scene::Entity& falls = s.addEntity("falls", s.addMesh(std::move(sheet)));
    falls.style = scene::MeshStyle::Water;
    falls.material.program = "falls";
    falls.material.doubleSided = true;
    s.waters.push_back({"falls", falling, 0.6f});
    return s;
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

    gpu::ImageF render(Arm& a, const Look& look, double seconds, bool fresh = true) {
        FrameTime time{};
        time.renderTime = seconds;
        time.deltaTime = 1.0 / 60.0;
        if (fresh) {
            a.renderer->resetTemporalHistory();
        }
        auto image = a.renderer->renderToImageFloat(fallsScene(look), time, kWide, kHigh);
        REQUIRE(image.has_value());
        return std::move(*image);
    }
};

glm::vec2 project(const Look& look, glm::vec3 p) {
    scene::Scene s;
    s.camera.position = look.eye;
    s.camera.target = look.target;
    s.camera.farPlane = 200.0f;
    const glm::vec4 clip = s.camera.projection(static_cast<float>(kWide) / kHigh) * s.camera.view() * glm::vec4(p, 1.0f);
    const glm::vec2 ndc = glm::vec2(clip) / clip.w;
    return {(ndc.x * 0.5f + 0.5f) * kWide, (0.5f - ndc.y * 0.5f) * kHigh};
}

// The mean colour a frame has over `base` in the box of pixels round two world points.
glm::dvec3 added(const gpu::ImageF& img, const gpu::ImageF& base, const Look& look, glm::vec3 a, glm::vec3 b) {
    const glm::vec2 pa = project(look, a), pb = project(look, b);
    const int x0 = std::clamp(static_cast<int>(std::min(pa.x, pb.x)), 0, static_cast<int>(kWide) - 1);
    const int x1 = std::clamp(static_cast<int>(std::max(pa.x, pb.x)) + 1, 1, static_cast<int>(kWide));
    const int y0 = std::clamp(static_cast<int>(std::min(pa.y, pb.y)), 0, static_cast<int>(kHigh) - 1);
    const int y1 = std::clamp(static_cast<int>(std::max(pa.y, pb.y)) + 1, 1, static_cast<int>(kHigh));
    glm::dvec3 sum(0.0);
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const float* p = img.pixel(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
            const float* q = base.pixel(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
            sum += glm::dvec3(p[0] - q[0], p[1] - q[1], p[2] - q[2]);
        }
    }
    REQUIRE((x1 - x0) * (y1 - y0) > 40);
    return sum / static_cast<double>((x1 - x0) * (y1 - y0));
}

} // namespace

TEST_CASE("a falls boils the pool it lands in and throws spray over it, in its own foam's colour", "[gpu][renderer][water][plunge]") {
    Bench bench;
    Arm live = bench.arm();
    Look look;
    look.foam = {0.9f, 0.3f, 0.1f};
    Look dry = look;
    dry.splash = 0.0f;
    const double t = 5.0;
    const gpu::ImageF base = bench.render(live, dry, t);
    const gpu::ImageF wet = bench.render(live, look, t);
    dumpWater(wet, "plunge");
    const glm::dvec3 foot = added(wet, base, look, {-0.9f, 0.0f, 0.1f}, {0.9f, 0.0f, 0.7f});
    const glm::dvec3 away = added(wet, base, look, {-0.9f, 0.0f, 3.0f}, {0.9f, 0.0f, 4.5f});
    INFO("at the foot " << foot.r << " " << foot.g << " " << foot.b << ", well away " << away.r);
    CHECK(foot.r > 0.1);
    CHECK(foot.r > 2.0 * foot.b); // the falls' colour, not the pool's
    CHECK(std::abs(away.r) < 0.05 * foot.r);
    // Spray stands above the water beside the curtain, where there is nothing but black behind it.
    const auto lit = [&](const gpu::ImageF& img, float lo, float hi) {
        double most = 0.0;
        for (const float side : {-1.0f, 1.0f}) {
            most += added(img, base, look, {side * 1.05f, lo, 0.2f}, {side * 1.5f, hi, 0.2f}).r;
        }
        return most;
    };
    const double low = lit(wet, 0.1f, 0.35f), high = lit(wet, 1.2f, 1.8f);
    INFO("spray just over the water " << low << ", high beside the falls " << high);
    CHECK(low > 1e-4);
    CHECK(high < 0.05 * low);
    // A taller falls does more; a stronger setting does too.
    Look small = look;
    small.drop = 0.5f;
    Look smallDry = small;
    smallDry.splash = 0.0f;
    const double little = added(bench.render(live, small, t), bench.render(live, smallDry, t), look, {-1.5f, 0.0f, 0.1f},
                                {1.5f, 0.0f, 1.4f})
                              .r;
    const double big = added(wet, base, look, {-1.5f, 0.0f, 0.1f}, {1.5f, 0.0f, 1.4f}).r;
    INFO("a half-metre falls " << little << ", two metres " << big);
    CHECK(little > 0.005);
    CHECK(big > 1.3 * little);
    CHECK(bench.ctx->errorCount() == 0);
}

TEST_CASE("a splash is the same frame however the second is reached, and moves between seconds", "[gpu][renderer][water][plunge]") {
    Bench bench;
    Arm played = bench.arm();
    Arm sought = bench.arm();
    const Look look;
    gpu::ImageF last = bench.render(played, look, 4.0);
    for (int i = 1; i <= 30; ++i) {
        last = bench.render(played, look, 4.0 + i / 60.0, false);
    }
    const gpu::ImageF seek = bench.render(sought, look, 4.0 + 30 / 60.0);
    CHECK(gpu::hashImage(last) == gpu::hashImage(seek));
    CHECK(gpu::hashImage(bench.render(sought, look, 4.0)) != gpu::hashImage(seek));
    // And backwards.
    bench.render(played, look, 9.0, false);
    CHECK(gpu::hashImage(bench.render(played, look, 4.0 + 30 / 60.0, false)) == gpu::hashImage(seek));
    CHECK(bench.ctx->errorCount() == 0);
}

TEST_CASE("the pool's foam and the spray do not come and go together", "[gpu][renderer][water][plunge]") {
    // Every drop and every patch of lace is reborn at an instant of its own, so the whole holds steady.
    Bench bench;
    Arm live = bench.arm();
    const Look look;
    std::vector<double> light;
    for (int i = 0; i < 24; ++i) {
        const std::vector<float> l = luminance(bench.render(live, look, 6.0 + 0.17 * i));
        double sum = 0.0;
        for (const float v : l) {
            sum += v;
        }
        light.push_back(sum / static_cast<double>(l.size()));
    }
    const auto [lo, hi] = std::minmax_element(light.begin(), light.end());
    INFO("least " << *lo << ", most " << *hi);
    CHECK(*lo > 0.0);
    CHECK(*hi / *lo < 1.25);
}

TEST_CASE("with no splash the surface is the one without the splash code", "[gpu][renderer][water][plunge][identity]") {
    int blocks = 0;
    std::string stripped = stripMarkedBlocks(readWaterShaderSource(), "---- plunge (ADR-3199) begin ----",
                                             "---- plunge (ADR-3199) end ----", &blocks);
    REQUIRE(blocks == 4);
    REQUIRE(stripped.find("plunge") == std::string::npos);
    stripped = stripMarkedBlocks(stripped, "---- contact ripples begin ----", "---- contact ripples end ----", &blocks);
    REQUIRE(blocks == 3);
    REQUIRE(stripped.find("waterContact") == std::string::npos);
    Bench bench;
    Arm live = bench.arm();
    Arm without = bench.arm({writeWaterShaderVariant("no-plunge", stripped)});
    Look look;
    look.splash = 0.0f;
    CHECK(gpu::hashImage(bench.render(live, look, 3.0)) == gpu::hashImage(bench.render(without, look, 3.0)));
    CHECK(bench.ctx->errorCount() == 0);
}
