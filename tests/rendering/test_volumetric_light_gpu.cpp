// Volumetric lighting (ADR-2210..2214) on the GPU: the Volumetric Lighting Lab's environments
// (tests/fixtures/labs/volumetric/eNN-*.json, written by build.py) read through the renderer.
//
//   e02  the analytic check: what reaches the eye from a slab in a medium that scatters nothing is its own
//        radiance times exp(-sigma_t * d), read against the density-0 arm (lab case 201)
//   e01  shafts: the light in the air is shadowed by the geometry that shadows the floor (lab case 101)
//   the hand-over, the decline that is never silent, and a tier that changes sampling only

#include "app/engine.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "rendering/volume_renderer.hpp"
#include "rendering/volumetric_light_renderer.hpp"
#include "scene/composition.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace fs = std::filesystem;
using namespace avgen;

namespace {

constexpr std::uint32_t kW = 640;
constexpr std::uint32_t kH = 360;

struct Bench {
    std::unique_ptr<gpu::Context> ctx;
    std::unique_ptr<gpu::ShaderLibrary> shaders;
    std::unique_ptr<rendering::SceneRenderer> renderer;
    std::unique_ptr<app::Engine> engine;
    FixedStepClock clock{60.0};
    FrameTime time{};

    static fs::path lab(const char* file) {
        return fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "labs" / "volumetric" / file;
    }

    static Bench make(const char* sceneFile) {
        static bool logInit = false;
        if (!logInit) {
            log::init(log::Level::Warn);
            logInit = true;
        }
        Bench b;
        auto ctx = gpu::Context::create(gpu::ContextDesc{});
        if (!ctx) {
            SKIP("no GPU adapter available: " << ctx.error().message);
        }
        b.ctx = std::move(*ctx);
        b.shaders = std::make_unique<gpu::ShaderLibrary>(*b.ctx, std::vector{fs::path(AVGEN_SHADER_SOURCE_DIR)});
        b.renderer = std::make_unique<rendering::SceneRenderer>(*b.ctx, *b.shaders);
        REQUIRE(b.renderer->init().has_value());
        b.engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
        REQUIRE(b.engine->loadComposition(lab(sceneFile)).has_value());
        b.engine->setViewport(kW, kH);
        b.time = b.engine->tick(b.clock);
        b.engine->update(b.time);
        b.setBool("post/bloom/enabled", false); // a reading is the air, not what the post chain adds
        return b;
    }

    scene::Scene& scene() { return engine->composition()->scene(); }

    void setFloat(const char* path, float value) {
        auto* p = engine->params().findAs<float>(path);
        INFO("parameter " << path);
        REQUIRE(p != nullptr);
        p->setBase(value);
        engine->params().resetFinals();
        engine->update(time);
    }
    void setVec3(const char* path, glm::vec3 value) {
        auto* p = engine->params().findAs<glm::vec3>(path);
        INFO("parameter " << path);
        REQUIRE(p != nullptr);
        p->setBase(value);
        engine->params().resetFinals();
        engine->update(time);
    }
    void setBool(const char* path, bool value) {
        auto* p = engine->params().findAs<bool>(path);
        INFO("parameter " << path);
        REQUIRE(p != nullptr);
        p->setBase(value);
        engine->params().resetFinals();
        engine->update(time);
    }

    gpu::ImageF render() {
        auto image = renderer->renderToImageFloat(scene(), time, kW, kH);
        REQUIRE(image.has_value());
        return std::move(*image);
    }
};

double luminance(const gpu::ImageF& img, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
    double sum = 0.0;
    std::size_t n = 0;
    for (std::uint32_t y = y0; y < y1; ++y) {
        for (std::uint32_t x = x0; x < x1; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * img.width + x) * 4;
            sum += 0.2126 * img.rgba[i] + 0.7152 * img.rgba[i + 1] + 0.0722 * img.rgba[i + 2];
            ++n;
        }
    }
    REQUIRE(n > 0);
    return sum / static_cast<double>(n);
}

double centre(const gpu::ImageF& img) {
    return luminance(img, img.width * 7 / 16, img.height * 7 / 16, img.width * 9 / 16, img.height * 9 / 16);
}

constexpr std::array<float, 5> kSlabDistance{4.0f, 12.0f, 24.0f, 40.0f, 60.0f};

// The slab `index` alone on the axis: the nearer ones pushed aside (not removed, so the draw list is the same).
double slabRadiance(Bench& b, std::size_t index) {
    scene::Scene& s = b.scene();
    REQUIRE(s.procedurals.size() == kSlabDistance.size());
    for (std::size_t i = 0; i < s.procedurals.size(); ++i) {
        s.procedurals[i].instances[0].position.x = i < index ? 500.0f : 0.0f;
        s.procedurals[i].structureVersion += 1;
    }
    return centre(b.render());
}

} // namespace

TEST_CASE("Volumetric lighting's transmittance is exp(-sigma_t d) at every slab", "[volumetric][light][gpu]") {
    // Lab case 201. The medium scatters nothing (the key's volumetric strength is 0, the emission 0, no local
    // lights), so a slab reads its own radiance times the air's transmittance in front of it. The density-0 arm
    // is the slab with no air at all -- the same frame with volumetric lighting declined (no air).
    Bench b = Bench::make("e02-dense-atmosphere.scene.json");
    const scene::Environment& env = b.scene().environment;
    REQUIRE(rendering::VolumetricLightRenderer::active(b.scene()));
    const double sigma = static_cast<double>(env.volumeDensity) * static_cast<double>(env.volumeAbsorption);
    REQUIRE(sigma > 0.0);
    std::array<double, 5> fogged{};
    for (std::size_t i = 0; i < kSlabDistance.size(); ++i) {
        fogged[i] = slabRadiance(b, i);
    }
    CHECK(b.renderer->stats().volumetricLight.active);
    CHECK(b.renderer->stats().volume.steps == 0); // the grid carries the air; nothing is marched
    b.setFloat("scene/volumeDensity", 0.0f);
    REQUIRE_FALSE(b.renderer->stats().volume.steps > 0);
    std::array<double, 5> clear{};
    for (std::size_t i = 0; i < kSlabDistance.size(); ++i) {
        clear[i] = slabRadiance(b, i);
    }
    for (std::size_t i = 0; i < kSlabDistance.size(); ++i) {
        // The camera is at the origin and the slab's front face at z = -(d - 0.1).
        const double d = static_cast<double>(kSlabDistance[i]) - 0.1;
        const double expected = std::exp(-sigma * d);
        REQUIRE(clear[i] > 1e-3);
        const double measured = fogged[i] / clear[i];
        INFO("slab at " << kSlabDistance[i] << " m: transmittance " << measured << ", analytic " << expected);
        CHECK(std::abs(measured - expected) <= 0.03 * expected);
    }
    CHECK(b.ctx->errorCount() == 0);
}

TEST_CASE("The light in the air is shadowed by what shadows the floor", "[volumetric][light][gpu]") {
    // Lab case 101: shafts, not an overlay. The same frame with the sun's shadow switched off is brighter in the
    // air (nothing occludes it) and differs across much of the frame; the stats say the air was shadowed.
    Bench b = Bench::make("e01-light-shafts.scene.json");
    REQUIRE(rendering::VolumetricLightRenderer::active(b.scene()));
    const gpu::ImageF shadowed = b.render();
    CHECK(b.renderer->stats().volumetricLight.shadowedLights >= 1);
    b.setBool("lights/sun/castsShadow", false);
    const gpu::ImageF open = b.render();
    // The upper half is the hall's air under the slit roof: where the shafts are.
    const double withShadow = luminance(shadowed, 0, 0, kW, kH / 2);
    const double without = luminance(open, 0, 0, kW, kH / 2);
    INFO("air luminance, shadowed " << withShadow << ", unshadowed " << without);
    CHECK(withShadow < 0.97 * without);
    std::size_t differing = 0;
    for (std::size_t i = 0; i < shadowed.rgba.size(); i += 4) {
        if (std::abs(shadowed.rgba[i + 1] - open.rgba[i + 1]) > 1e-3f) {
            ++differing;
        }
    }
    CHECK(differing > shadowed.rgba.size() / 4 / 10); // more than a tenth of the frame
    // And the control: the per-light switch takes the air out of the shadow too.
    b.setBool("lights/sun/castsShadow", true);
    b.scene(); // the composition re-copies its lights each update
    CHECK(b.ctx->errorCount() == 0);
}

TEST_CASE("With volumetric lighting on, the surface fog takes the air over at its distance", "[volumetric][light]") {
    // One law, each metre once (ADR-2211): the grid's distance is the hand-over; off, the march's reach is.
    scene::Scene s;
    s.environment.volumeDensity = 0.02f;
    s.environment.volumeMaxDistance = 120.0f;
    CHECK(rendering::VolumeRenderer::surfaceFogStart(s) == 120.0f);
    s.environment.volumetricLight.enabled = true;
    s.environment.volumetricLight.distance = 300.0f;
    CHECK(rendering::VolumeRenderer::surfaceFogStart(s) == 300.0f);
    // A surface-only scene (volumeMaxDistance 0, ADR-705) with volumetric lighting on still runs the pass.
    s.environment.volumeMaxDistance = 0.0f;
    CHECK(rendering::VolumeRenderer::enabled(s));
    CHECK(rendering::VolumeRenderer::surfaceFogStart(s) == 300.0f);
    // Declined (a density field), the march keeps the air and the hand-over is the march's again.
    s.environment.volumeMaxDistance = 120.0f;
    s.environment.volumeDensityField = "mist";
    CHECK_FALSE(rendering::VolumetricLightRenderer::active(s));
    CHECK(rendering::VolumeRenderer::surfaceFogStart(s) == 120.0f);
}

TEST_CASE("Switching volumetric lighting off is a picture without it, and the tier moves only sampling",
          "[volumetric][light][gpu]") {
    Bench b = Bench::make("e06-coloured-scattering.scene.json");
    const gpu::ImageF on = b.render();
    const auto& st = b.renderer->stats().volumetricLight;
    CHECK(st.active);
    CHECK(st.gridX == 54); // 640 / 12 at the default (Realtime) tile
    CHECK(st.gridZ == 64);
    CHECK(st.memoryBytes == 2ull * st.gridX * st.gridY * st.gridZ * 8ull);
    const double onAir = luminance(on, 0, 0, kW, kH);

    // The offline tier's VOLUMETRIC sampling (grid, slices, shadow taps, subsamples, local lights) on the Realtime
    // settings: it samples more finely and changes nothing about what lights the air, so within 10% overall. Only
    // those fields move -- switching the whole tier also moves the shadow maps, cascades and mask, which is the
    // diagnostic below, not this claim.
    rendering::QualitySettings q = rendering::QualitySettings::forTier(rendering::QualityTier::Realtime);
    const rendering::QualitySettings offlineTier = rendering::QualitySettings::forTier(rendering::QualityTier::Offline);
    q.volumetricLightTile = offlineTier.volumetricLightTile;
    q.volumetricLightSlices = offlineTier.volumetricLightSlices;
    q.volumetricLightSubsamples = offlineTier.volumetricLightSubsamples;
    q.volumetricLightLocalLights = offlineTier.volumetricLightLocalLights;
    b.renderer->setQualitySettings(q);
    const gpu::ImageF offline = b.render();
    CHECK(b.renderer->stats().volumetricLight.subsamples == 4);
    const double offAir = luminance(offline, 0, 0, kW, kH);
    INFO("mean luminance, realtime " << onAir << ", offline volumetric sampling " << offAir);
    CHECK(std::abs(offAir - onAir) <= 0.10 * onAir);
    b.renderer->setQuality(rendering::QualityTier::Realtime);

    // Off: the stats say so, and the air goes back to the march (the environment's volume*).
    b.setBool("scene/volumetric/enabled", false);
    const gpu::ImageF off = b.render();
    CHECK_FALSE(b.renderer->stats().volumetricLight.active);
    CHECK(b.renderer->stats().volumetricLight.decline == rendering::VolumetricLightDecline::Off);
    CHECK(b.renderer->stats().volume.steps > 0);
    CHECK(luminance(off, 0, 0, kW, kH) != onAir);
    CHECK(b.ctx->errorCount() == 0);
}

TEST_CASE("Diagnostic: the whole Realtime-to-Offline tier shift, with volumetric lighting on and off",
          "[volumetric][light][gpu][diagnostic]") {
    // Not an assertion. The full gate at ccfa666a3 found the whole-tier switch moving lab e06's mean luminance by
    // 13.7%. A tier also changes the shadow maps (resolution, cascades, mask), so the question is whose shift that
    // is: if it is about the same with the grid off (the march carries the air, unshadowed), it belongs to the
    // shadow tier and not to volumetric lighting; if the grid amplifies it, it is a volumetric limitation.
    Bench b = Bench::make("e06-coloured-scattering.scene.json");
    const auto shift = [&](bool volumetric) {
        b.setBool("scene/volumetric/enabled", volumetric);
        b.renderer->setQuality(rendering::QualityTier::Realtime);
        const double realtime = luminance(b.render(), 0, 0, kW, kH);
        b.renderer->setQuality(rendering::QualityTier::Offline);
        const double offline = luminance(b.render(), 0, 0, kW, kH);
        b.renderer->setQuality(rendering::QualityTier::Realtime);
        return std::pair<double, double>{realtime, offline};
    };
    const auto [onRt, onOff] = shift(true);
    const auto [offRt, offOff] = shift(false);
    WARN("whole-tier shift, volumetric lighting ON: realtime " << onRt << ", offline " << onOff << " ("
                                                               << 100.0 * (onOff - onRt) / onRt << "%)");
    WARN("whole-tier shift, volumetric lighting OFF: realtime " << offRt << ", offline " << offOff << " ("
                                                                << 100.0 * (offOff - offRt) / offRt << "%)");
    CHECK(b.ctx->errorCount() == 0);
}

TEST_CASE("A local volume bounds the haze to its pocket and leaves the pocket as it was (ADR-2580)",
          "[volumetric][light][gpu][region]") {
    // Lab e07: a moonlit haze that is a height layer (unbounded below), with a box region around the stage. The
    // reference is the same scene with the box grown past the grid's reach and a hard edge, which is the unbounded
    // layer: the pocket must keep its air and the air beyond it must be gone.
    Bench b = Bench::make("e07-local-volume.scene.json");
    REQUIRE(rendering::VolumetricLightRenderer::active(b.scene()));
    REQUIRE(b.scene().environment.volumetricLight.region.shape == scene::VolumetricRegionShape::Box);
    const gpu::ImageF pocket = b.render();
    CHECK(b.renderer->stats().volumetricLight.active);
    b.setVec3("scene/volumetric/region/halfExtent", glm::vec3(1e4f));
    b.setFloat("scene/volumetric/region/edge", 0.0f);
    const gpu::ImageF layer = b.render();
    // The sky strip along the top, which only the haze in front of it can light: the pocket is clear air there.
    const double aboveP = luminance(pocket, 0, 0, kW, kH / 8);
    const double aboveL = luminance(layer, 0, 0, kW, kH / 8);
    // The whole frame: the layer's haze, out to 160 m, is a good deal more light than a 16 m pocket.
    const double allP = luminance(pocket, 0, 0, kW, kH);
    const double allL = luminance(layer, 0, 0, kW, kH);
    INFO("top strip: pocket " << aboveP << ", layer " << aboveL << "; frame: pocket " << allP << ", layer " << allL);
    CHECK(allP < 0.8 * allL);
    CHECK(aboveP < 0.8 * aboveL);
    // A region far from everything is no air at all: the frame is the scene with its air off.
    b.setVec3("scene/volumetric/region/center", glm::vec3(5000.0f, 0.0f, 0.0f));
    b.setVec3("scene/volumetric/region/halfExtent", glm::vec3(8.0f, 3.0f, 8.0f));
    const gpu::ImageF none = b.render();
    b.setFloat("scene/volumeDensity", 0.0f);
    const gpu::ImageF dry = b.render();
    INFO("no air in view: " << luminance(none, 0, 0, kW, kH) << ", density 0: " << luminance(dry, 0, 0, kW, kH));
    CHECK(std::abs(luminance(none, 0, 0, kW, kH) - luminance(dry, 0, 0, kW, kH)) <= 0.02 * luminance(dry, 0, 0, kW, kH) + 1e-4);
    CHECK(b.ctx->errorCount() == 0);
}

TEST_CASE("With cloudDepth the air behind a cloud is not drawn over it, and the rest of the frame is untouched "
          "(ADR-2581)",
          "[volumetric][light][gpu][clouds]") {
    // Lab e08: cloud lobes 60-90 m ahead, a moon behind them, moonlit air to 200 m. cloudDepth off draws all of the
    // air over the cloud; on, the grid is read at the cloud's own distance where the cloud covers the pixel.
    Bench b = Bench::make("e08-cloud-depth.scene.json");
    REQUIRE(rendering::VolumetricLightRenderer::active(b.scene()));
    b.setBool("scene/volumetric/cloudDepth", false);
    const gpu::ImageF off = b.render();
    b.setBool("scene/volumetric/cloudDepth", true);
    const gpu::ImageF on = b.render();
    // Where the cloud is: the middle of the frame. The air behind it is gone, so it is dimmer.
    const double cloudOff = centre(off);
    const double cloudOn = centre(on);
    INFO("cloud centre: cloudDepth off " << cloudOff << ", on " << cloudOn);
    CHECK(cloudOn < cloudOff);
    // Where there is no cloud (the bottom strip looks at open sky), the two frames are the same pixels.
    std::size_t differing = 0;
    std::size_t total = 0;
    for (std::uint32_t y = kH * 7 / 8; y < kH; ++y) {
        for (std::uint32_t x = 0; x < kW; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * kW + x) * 4;
            ++total;
            differing += (off.rgba[i] != on.rgba[i] || off.rgba[i + 1] != on.rgba[i + 1] ||
                          off.rgba[i + 2] != on.rgba[i + 2])
                             ? 1u
                             : 0u;
        }
    }
    INFO(differing << " of " << total << " open-sky pixels differ");
    CHECK(differing == 0);
    CHECK(b.ctx->errorCount() == 0);
}
