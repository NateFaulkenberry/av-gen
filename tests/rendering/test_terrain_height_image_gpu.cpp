// A terrain's `heightImage` through the whole renderer (ADR-3143): the same terrain node drawn without and with a
// height image is a different picture, the difference is a hill where the image says there is one, and the surface the
// camera floor reads (`terrainQuery`) is the surface that was drawn.

#include "assets/asset_registry.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/composition.hpp"
#include "scene/scene.hpp"
#include "support/height_png.hpp"
#include "support/temp_dir.hpp"
#include "world/terrain_query.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>
#include <memory>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kWidth = 320;
constexpr std::uint32_t kHeight = 180;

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

struct Harness {
    std::unique_ptr<gpu::Context> ctx = makeContext();
    gpu::ShaderLibrary shaders{*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)}};
    rendering::SceneRenderer renderer{*ctx, shaders};
    Harness() { REQUIRE(renderer.init().has_value()); }
    gpu::Image8 render(const scene::Scene& s) {
        FrameTime t{};
        t.renderTime = 1.0;
        renderer.resetTemporalHistory();
        auto first = renderer.renderToImage(s, t, kWidth, kHeight);
        REQUIRE(first.has_value());
        auto img = renderer.renderToImage(s, t, kWidth, kHeight);
        REQUIRE(img.has_value());
        return std::move(*img);
    }
};

// A round hill 30 m high in the middle of a 120 m world, level at its edge.
double hill(std::uint32_t x, std::uint32_t y) {
    const double u = (static_cast<double>(x) / 63.0 - 0.5) * 2.0;
    const double v = (static_cast<double>(y) / 63.0 - 0.5) * 2.0;
    return std::max(0.0, 1.0 - std::sqrt(u * u + v * v));
}

struct Fixture {
    fs::path dir = testsupport::processTempDir() / "terrain_height_image_gpu";
    assets::AssetRegistry registry{dir};
    params::ParameterSet params;
    params::Modulator modulator;
    std::unique_ptr<scene::Composition> comp;

    explicit Fixture(bool withImage) {
        fs::create_directories(dir / "art");
        testsupport::writeHeightPng16(dir / "art/hill.png", 64, 64, hill);
        nlohmann::json world{{"name", "hill"}, {"size", {120, 120}}, {"layers", nlohmann::json::array()},
                             {"features", nlohmann::json::array()}};
        if (withImage) {
            world["heightImage"] = "art/hill.png";
            world["imageHeight"] = 30.0;
            world["imageBlend"] = 1.0;
        }
        const nlohmann::json terrain{{"name", "ground"}, {"kind", "terrain"}, {"world", world},
                                     {"terrain", {{"chunkSize", 30.0}, {"resolution", 24}, {"lodLevels", 1}}}};
        const nlohmann::json document{
            {"format", "avgen-scene"},
            {"version", 1},
            {"name", "hill"},
            {"camera", {{"mode", 1}, {"position", {0.0, 12.0, 95.0}}, {"target", {0.0, 8.0, 0.0}}, {"fov", 50.0}}},
            {"environment", {{"background", {0.2, 0.3, 0.5}}, {"intensity", 1.0}}},
            {"nodes", {terrain}}};
        auto loaded = scene::Composition::fromJson(document, registry);
        if (!loaded) {
            FAIL(loaded.error().message);
        }
        comp = std::move(*loaded);
        comp->attach(params, modulator);
        for (int i = 0; i < 3; ++i) {
            params.resetFinals();
            FrameTime t{};
            t.renderTime = 1.0;
            comp->update(t);
        }
    }
};

} // namespace

TEST_CASE("A terrain with a height image draws differently from flat, as a hill, and the camera floor is the hill",
          "[gpu][terrain][height-image]") {
    Harness h;
    gpu::Image8 flat;
    gpu::Image8 hilly;
    float centre = 0.0f;
    float rim = 0.0f;
    {
        Fixture f(false);
        flat = h.render(f.comp->scene());
        CHECK(f.comp->terrainQuery().heightAt({0.0f, 0.0f}) < 0.01f);
    }
    {
        Fixture f(true);
        hilly = h.render(f.comp->scene());
        const world::TerrainQuery q = f.comp->terrainQuery();
        REQUIRE(q.valid());
        centre = q.heightAt({0.0f, 0.0f});
        rim = q.heightAt({58.0f, 58.0f});
        // What `followClearance` keeps the eye above: the hill's top, not the flat plane under it.
        CHECK(q.surfaceAt({0.0f, 0.0f}) > 28.0f);
    }
    CHECK(centre > 28.0f);
    CHECK(rim < 1.0f);
    std::size_t changed = 0;
    std::size_t upperHalfChanged = 0;
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const std::uint8_t* a = flat.pixel(x, y);
            const std::uint8_t* b = hilly.pixel(x, y);
            if (std::abs(a[0] - b[0]) + std::abs(a[1] - b[1]) + std::abs(a[2] - b[2]) > 12) {
                ++changed;
                upperHalfChanged += y < kHeight / 2 ? 1 : 0;
            }
        }
    }
    INFO(changed << " pixels differ, " << upperHalfChanged << " of them in the upper half (the hill against the sky)");
    CHECK(changed > 2500);
    CHECK(upperHalfChanged > 500); // the flat ground never reaches that high in the frame
    CHECK(gpu::hashImage(flat) != gpu::hashImage(hilly));
}
