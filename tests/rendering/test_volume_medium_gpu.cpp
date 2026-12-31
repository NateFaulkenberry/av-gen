// ADR-3176: the placed volume with its own colour, on the GPU.
//
// Each case is a claim an artist would check by eye, made to fail by taking its line out of the march:
//   1. Its colour shows where it stands and nothing shows outside its box (the albedo term, the box test).
//   2. Two volumes with different colours both show (the slots, the per-volume names).
//   3. It glows with no light in the scene (the emission term), and with a temperature grid only its hot half does.
//   4. It shades itself: the side away from the light darkens, and more with the shadow on than off.
//   5. A moving volume plays on the scene clock and a seek renders the very pixels play rendered (byte for byte).
//   6. [.perf] its cost at 1080p, one volume and three.
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/pipeline_compile.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene.hpp"
#include "spatial/field.hpp"
#include "spatial/grid_field.hpp"
#include "spatial/grid_frames.hpp"
#include "world/atmospherics.hpp"
#include "world/effects/effect_registry.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace avgen;

namespace {

constexpr std::uint32_t kSize = 96;
constexpr int kRes = 16;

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

// An empty black world with one camera 40 m down +Z looking at the origin, and no environment fog: the placed volumes
// are the only air.
scene::Scene emptyScene() {
    scene::Scene s;
    s.environment.backgroundColor = glm::vec3(0.0f);
    s.environment.showSkybox = false;
    s.environment.volumeDensity = 0.0f;
    s.environment.volumeScattering = 1.0f;
    s.environment.volumeAbsorption = 1.0f;
    s.environment.volumeAnisotropy = 0.0f;
    s.environment.volumeSteps = 64;
    s.environment.volumeMaxDistance = 400.0f;
    s.camera.position = {0.0f, 0.0f, 40.0f};
    s.camera.target = {0.0f, 0.0f, 0.0f};
    s.camera.fovYRadians = 0.87266f;
    s.camera.nearPlane = 0.5f;
    s.camera.farPlane = 600.0f;
    return s;
}

void addLight(scene::Scene& s, glm::vec3 travelling, float intensity) {
    scene::PunctualLight key;
    key.direction = glm::normalize(travelling);
    key.intensity = intensity;
    key.volumetricStrength = 1.0f;
    key.color = glm::vec3(1.0f);
    s.addLight(key);
}

// A scalar grid over [-1, 1]^3 whose cell is `value(x, y, z)` for the cell's centre in [-1, 1]^3, with a field that reads
// it, both named `name` (+ "Density" for the field).
template <class F>
void addGrid(scene::Scene& s, const std::string& name, F&& value) {
    spatial::GridField g;
    g.name = name;
    g.mode = spatial::GridMode::Scalar;
    g.resolution = {kRes, kRes, kRes};
    g.boundsMin = glm::vec3(-1.0f);
    g.boundsMax = glm::vec3(1.0f);
    for (int k = 0; k < kRes; ++k) {
        for (int j = 0; j < kRes; ++j) {
            for (int i = 0; i < kRes; ++i) {
                const glm::vec3 c = (glm::vec3(i, j, k) + 0.5f) / static_cast<float>(kRes) * 2.0f - 1.0f;
                g.initial.push_back(value(c));
            }
        }
    }
    REQUIRE(g.validate().has_value());
    s.fields.grids.push_back(g);
    spatial::FieldSpec f;
    f.name = name + "Density";
    f.kind = spatial::FieldKind::Grid;
    f.reference = name;
    s.fields.fields.push_back(f);
}

struct Placed {
    glm::vec3 centre{0.0f};
    glm::vec3 size{10.0f};
    glm::vec3 colour{0.8f};
    float density = 4.0f;
    float emission = 0.0f;
    glm::vec3 glow{1.0f, 0.4f, 0.1f};
    float shadow = 0.0f;
    std::string grid;
    std::string temperature;
};

// Seats one volume in the next medium slot, through the one packer the engine uses.
void place(scene::Scene& s, const Placed& p, const std::string& id) {
    world::EffectInstance e = world::makeEffect(world::EffectKind::Volume, id);
    e.values.setFloat("volume/centerX", p.centre.x);
    e.values.setFloat("volume/centerY", p.centre.y);
    e.values.setFloat("volume/centerZ", p.centre.z);
    e.values.setFloat("volume/sizeX", p.size.x);
    e.values.setFloat("volume/sizeY", p.size.y);
    e.values.setFloat("volume/sizeZ", p.size.z);
    e.values.setFloat("volume/density", p.density);
    e.values.setColor("volume/color", p.colour);
    e.values.setFloat("volume/emission", p.emission);
    e.values.setColor("volume/emissionColor", p.glow);
    e.values.setFloat("volume/selfShadow", p.shadow);
    e.values.setText("volume/grid", p.grid);
    e.values.setText("volume/temperatureGrid", p.temperature);
    const std::size_t slot = s.atmospherics.mediumCount++;
    world::packMediumSlot(e, 1.0f, s.atmospherics.media[slot]);
    // The names travel beside the slot, not in its lanes (`buildAtmosphericFrame` does this step for a scene).
    world::effectSchema(world::EffectKind::Volume)->resolve.source(e, s.atmospherics.mediaSource[slot]);
}

gpu::ImageF shot(rendering::SceneRenderer& renderer, const scene::Scene& s, double t = 1.0, std::uint64_t frame = 0,
                 std::uint32_t size = kSize) {
    FrameTime time{};
    time.renderTime = t;
    time.deltaTime = 1.0 / 60.0;
    time.frameIndex = frame;
    auto image = renderer.renderToImageFloat(s, time, size, size);
    REQUIRE(image.has_value());
    return std::move(*image);
}

glm::vec3 rgbAt(const gpu::ImageF& image, std::uint32_t x, std::uint32_t y) {
    const float* p = image.pixel(x, y);
    return {p[0], p[1], p[2]};
}

// The mean colour of a block of pixels.
glm::vec3 meanOf(const gpu::ImageF& image, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
    glm::vec3 sum(0.0f);
    int n = 0;
    for (std::uint32_t y = y0; y < y1; ++y) {
        for (std::uint32_t x = x0; x < x1; ++x) {
            sum += rgbAt(image, x, y);
            ++n;
        }
    }
    return sum / static_cast<float>(std::max(n, 1));
}

float luma(glm::vec3 c) { return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b; }

std::filesystem::path scratch(const char* name) {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / (std::string(name) + "_" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    return dir;
}

// ADR-3384: a frame of smoke, drawn on the live tiers by a pipeline without the environment's self-shadow, the tornado
// and the vortex. Two shaded balls and, when asked, a ground fog through them.
scene::Scene smokeScene(bool withFog) {
    scene::Scene s = emptyScene();
    addLight(s, {-1.0f, -0.3f, -0.4f}, 6.0f);
    scene::PunctualLight lamp; // one whose range ends inside the picture
    lamp.type = scene::PunctualLight::Type::Point;
    lamp.position = {-14.0f, 2.0f, 4.0f};
    lamp.range = 12.0f;
    lamp.intensity = 300.0f;
    lamp.color = {1.0f, 0.4f, 0.1f};
    lamp.volumetricStrength = 1.0f;
    s.addLight(lamp);
    addGrid(s, "ball", [](glm::vec3 c) { return std::max(0.0f, 1.0f - glm::length(c)); });
    for (int i = 0; i < 2; ++i) {
        Placed p;
        p.centre = {static_cast<float>(i) * 16.0f - 8.0f, 0.0f, 0.0f};
        p.size = glm::vec3(14.0f);
        p.shadow = 1.0f;
        p.grid = "ballDensity";
        place(s, p, "ball" + std::to_string(i));
    }
    if (withFog) {
        world::EffectInstance e = world::makeEffect(world::EffectKind::VolumetricFog, "bank");
        e.vortex.field.radius = 30.0f;
        e.vortex.field.thickness = 10.0f;
        e.vortex.density = 0.6f;
        e.vortex.emission = 0.2f;
        e.vortex.scattering = 1.0f;
        world::packMediumSlot(e, 1.0f, s.atmospherics.media[s.atmospherics.mediumCount++]);
    }
    return s;
}

float worstDifference(const gpu::ImageF& a, const gpu::ImageF& b) {
    float worst = 0.0f;
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            const glm::vec3 d = glm::abs(rgbAt(a, x, y) - rgbAt(b, x, y));
            worst = std::max({worst, d.r, d.g, d.b});
        }
    }
    return worst;
}

} // namespace

TEST_CASE("a frame of smoke is drawn without what it does not use, and is the same picture",
          "[volume][gpu][adr3384]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    rendering::QualitySettings q = rendering::QualitySettings::forTier(rendering::QualityTier::High);
    for (const bool withFog : {false, true}) {
        INFO("with fog: " << withFog);
        const scene::Scene s = smokeScene(withFog);
        q.volumeSpecialised = true;
        renderer.setQualitySettings(q);
        const gpu::ImageF special = shot(renderer, s);
        CHECK(renderer.stats().volume.smokeMarch);
        CHECK_FALSE(renderer.stats().volume.plainMarch);
        CHECK(renderer.stats().volume.placedShaded == 1);
        q.volumeSpecialised = false;
        renderer.setQualitySettings(q);
        const gpu::ImageF general = shot(renderer, s);
        CHECK_FALSE(renderer.stats().volume.smokeMarch);
        CHECK(luma(meanOf(general, 20, 40, 76, 56)) > 0.02f); // two black frames are identical for free
        CHECK(worstDifference(special, general) < 0.002f);    // under half a level of 255: rounding, never a shape
        // and the shadow is in it: the same smoke unshaded is another picture
        scene::Scene unshaded = s;
        for (std::size_t slot = 0; slot < 2; ++slot) {
            unshaded.atmospherics.media[slot].lane[4].z = 0.0f;
        }
        q.volumeSpecialised = true;
        renderer.setQualitySettings(q);
        CHECK(worstDifference(special, shot(renderer, unshaded)) > 0.01f);
        CHECK(renderer.stats().volume.smokeMarch);
    }
    renderer.setQualitySettings(rendering::QualitySettings::forTier(rendering::QualityTier::Offline));
    (void)shot(renderer, smokeScene(true));
    CHECK_FALSE(renderer.stats().volume.smokeMarch); // an offline picture keeps the shader as it is written
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("a medium added to smoke, or taken away, while playing never waits for a pipeline or changes the rest",
          "[volume][gpu][adr3384]") {
    // The live editor's mode: the smoke's pipeline compiles behind the frames and the general one draws until it lands.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    renderer.setInteractivePipelineDeferral(true);
    renderer.setQualitySettings(rendering::QualitySettings::forTier(rendering::QualityTier::High));
    const scene::Scene smoke = smokeScene(false);
    const auto land = [&] {
        for (int i = 0; i < 6000 && renderer.volumes().pendingPipelines() > 0; ++i) {
            ctx->processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(renderer.volumes().pendingPipelines() == 0);
    };
    const gpu::ImageF before = shot(renderer, smoke); // asked for, and drawn without waiting
    CHECK_FALSE(renderer.stats().volume.smokeMarch);
    land();
    const gpu::ImageF after = shot(renderer, smoke);
    CHECK(renderer.stats().volume.smokeMarch);
    CHECK(worstDifference(before, after) < 0.002f); // no pop as it goes over

    gpu::clearPipelineStartLog();
    (void)shot(renderer, smokeScene(true)); // a fog beside it: the same pipeline
    CHECK(renderer.stats().volume.smokeMarch);
    scene::Scene stormy = smoke; // a vortex: the general one, in this frame
    world::packMediumSlot(world::makeEffect(world::EffectKind::Vortex, "vortex"), 1.0f,
                          stormy.atmospherics.media[stormy.atmospherics.mediumCount++]);
    (void)shot(renderer, stormy);
    CHECK_FALSE(renderer.stats().volume.smokeMarch);
    const gpu::ImageF back = shot(renderer, smoke);
    CHECK(renderer.stats().volume.smokeMarch);
    CHECK(worstDifference(back, after) == 0.0f);
    for (const std::string& label : gpu::pipelineStartLog()) { // nothing was compiled for any of it
        INFO(label);
        CHECK(label.find("volume") == std::string::npos);
    }
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("a coloured volume shows its colour where it stands and nothing outside its box",
          "[volume][gpu][adr3176]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());

    // A THIN box, 2 m wide and 20 m deep, with a cylinder round it 10 m in radius: the march clips to that cylinder, so
    // what keeps a ray 5 or 7 m to one side of the strip (inside the cylinder, outside the box) black is the box itself.
    // (The march runs at half resolution and the composite spreads an edge by a pixel or two, so the pixels checked are
    // ten or more away from the strip's edge.)
    scene::Scene s = emptyScene();
    addLight(s, {0.0f, 0.0f, -1.0f}, 6.0f); // from the camera's side, so the face the camera sees is the lit one
    addGrid(s, "plume", [](glm::vec3) { return 1.0f; });
    Placed green;
    green.colour = {0.1f, 0.9f, 0.15f};
    green.size = {2.0f, 12.0f, 20.0f};
    green.grid = "plumeDensity";
    place(s, green, "green");

    const gpu::ImageF img = shot(renderer, s);
    const glm::vec3 inside = meanOf(img, 46, 40, 51, 56);
    INFO("inside " << inside.r << " " << inside.g << " " << inside.b);
    CHECK(inside.g > 0.02f);
    CHECK(inside.g > inside.r * 3.0f);
    CHECK(inside.g > inside.b * 3.0f);
    // Nothing outside the box: the corners, and the columns to either side of the strip.
    for (const auto& corner : {std::pair{2u, 2u}, std::pair{93u, 2u}, std::pair{2u, 93u}, std::pair{93u, 93u}}) {
        const glm::vec3 c = rgbAt(img, corner.first, corner.second);
        INFO("outside at " << corner.first << "," << corner.second);
        CHECK(luma(c) < 0.01f * luma(inside));
    }
    for (const std::uint32_t column : {30u, 32u, 34u, 62u, 64u, 66u}) {
        const glm::vec3 c = meanOf(img, column, 44, column + 1, 52);
        INFO("beside the box, column " << column << ": " << luma(c) << " against " << luma(inside) << " inside");
        CHECK(luma(c) < 0.01f * luma(inside));
    }
    CHECK(ctx->errorCount() == 0);

    SECTION("a name that is not a grid draws nothing, and it is not an error") {
        scene::Scene bad = emptyScene();
        addLight(bad, {0.0f, 0.0f, -1.0f}, 6.0f);
        Placed lost = green;
        lost.grid = "noSuchField";
        place(bad, lost, "lost");
        const gpu::ImageF none = shot(renderer, bad);
        CHECK(luma(meanOf(none, 46, 40, 51, 56)) < 0.01f * luma(inside));
    }
}

TEST_CASE("two volumes with different colours both show", "[volume][gpu][adr3176]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());

    scene::Scene s = emptyScene();
    addLight(s, {0.0f, 0.0f, -1.0f}, 6.0f);
    addGrid(s, "left", [](glm::vec3) { return 1.0f; });
    addGrid(s, "right", [](glm::vec3) { return 1.0f; });
    Placed a;
    a.centre = {-7.0f, 0.0f, 0.0f};
    a.size = glm::vec3(8.0f);
    a.colour = {0.9f, 0.1f, 0.1f};
    a.grid = "leftDensity";
    Placed b = a;
    b.centre = {7.0f, 0.0f, 0.0f};
    b.colour = {0.1f, 0.2f, 0.9f};
    b.grid = "rightDensity";
    place(s, a, "red");
    place(s, b, "blue");

    const gpu::ImageF img = shot(renderer, s);
    const glm::vec3 l = meanOf(img, 20, 42, 34, 54);
    const glm::vec3 r = meanOf(img, 62, 42, 76, 54);
    INFO("left " << l.r << " " << l.g << " " << l.b << "  right " << r.r << " " << r.g << " " << r.b);
    CHECK(l.r > 0.02f);
    CHECK(l.r > l.b * 3.0f);
    CHECK(r.b > 0.02f);
    CHECK(r.b > r.r * 3.0f);
    // and the gap between them is empty
    CHECK(luma(meanOf(img, 44, 42, 52, 54)) < 0.02f * std::min(luma(l), luma(r)));
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("a volume glows with no light in the scene, and its glow follows a temperature grid",
          "[volume][gpu][adr3176]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());

    scene::Scene s = emptyScene(); // no light at all
    addGrid(s, "plume", [](glm::vec3) { return 1.0f; });
    // Hot on the left half of the box (x < 0), cold on the right.
    addGrid(s, "heat", [](glm::vec3 c) { return c.x < 0.0f ? 1.0f : 0.0f; });
    Placed p;
    p.colour = glm::vec3(0.0f);
    p.density = 2.0f;
    p.emission = 3.0f;
    p.glow = {0.0f, 0.2f, 1.0f};
    p.grid = "plumeDensity";

    SECTION("an even glow with no temperature grid") {
        place(s, p, "glow");
        const gpu::ImageF img = shot(renderer, s);
        const glm::vec3 c = meanOf(img, 40, 40, 56, 56);
        INFO(c.r << " " << c.g << " " << c.b);
        CHECK(c.b > 0.02f);
        CHECK(c.b > c.r * 5.0f);
        // the same volume with the glow off is black: nothing else lights it
        Placed dark = p;
        dark.emission = 0.0f;
        scene::Scene off = emptyScene();
        addGrid(off, "plume", [](glm::vec3) { return 1.0f; });
        place(off, dark, "dark");
        CHECK(luma(meanOf(shot(renderer, off), 40, 40, 56, 56)) < 1e-5f);
    }
    SECTION("with a temperature grid only the hot half glows") {
        p.temperature = "heatDensity";
        place(s, p, "glow");
        const gpu::ImageF img = shot(renderer, s);
        const glm::vec3 hot = meanOf(img, 38, 42, 46, 54);  // x < 0 side of the box
        const glm::vec3 cold = meanOf(img, 50, 42, 58, 54); // x > 0 side
        INFO("hot " << hot.b << " cold " << cold.b);
        CHECK(hot.b > 0.02f);
        CHECK(cold.b < hot.b * 0.15f);
    }
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("smoke behind a lamp does not shade the light in front of it", "[volume][gpu][adr3384]") {
    // A lamp in the middle of a box of thin smoke. What the left half gets from it cannot depend on what stands to the
    // right of the lamp.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    const auto sceneWith = [](float behind) {
        scene::Scene s = emptyScene();
        scene::PunctualLight lamp;
        lamp.type = scene::PunctualLight::Type::Point;
        lamp.intensity = 200.0f;
        lamp.volumetricStrength = 1.0f;
        s.addLight(lamp);
        addGrid(s, "smoke", [behind](glm::vec3 c) { return c.x > 0.3f ? behind : 0.1f; });
        Placed p;
        p.size = glm::vec3(14.0f);
        p.shadow = 1.0f;
        p.grid = "smokeDensity";
        place(s, p, "smoke");
        return s;
    };
    for (const rendering::QualityTier tier : {rendering::QualityTier::High, rendering::QualityTier::Offline}) {
        INFO("tier " << static_cast<int>(tier));
        renderer.setQualitySettings(rendering::QualitySettings::forTier(tier));
        const auto left = [](const gpu::ImageF& i) { return luma(meanOf(i, 34, 40, 44, 56)); };
        const float open = left(shot(renderer, sceneWith(0.1f)));
        const float backed = left(shot(renderer, sceneWith(6.0f)));
        INFO("thin smoke all through " << open << ", thick smoke behind the lamp " << backed);
        CHECK(open > 0.005f);
        CHECK(std::abs(backed - open) < open * 0.01f);
    }
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("a volume shades itself: its far side darkens, and more with the shadow on", "[volume][gpu][adr3176]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    renderer.setQualitySettings(rendering::QualitySettings::forTier(rendering::QualityTier::Offline)); // the full march

    const auto build = [&](float shadow) {
        scene::Scene s = emptyScene();
        addLight(s, {-1.0f, 0.0f, 0.0f}, 8.0f); // travelling -X, so it arrives from +X
        addGrid(s, "plume", [](glm::vec3) { return 1.0f; });
        Placed p;
        p.colour = glm::vec3(0.9f);
        p.size = glm::vec3(14.0f);
        p.density = 5.0f;
        p.shadow = shadow;
        p.grid = "plumeDensity";
        place(s, p, "plume");
        return s;
    };
    const gpu::ImageF off = shot(renderer, build(0.0f));
    const gpu::ImageF on = shot(renderer, build(2.0f));
    // The light side is +X (the right of the frame); the far side is the left.
    const auto sides = [](const gpu::ImageF& img) {
        return std::pair{luma(meanOf(img, 36, 40, 46, 56)), luma(meanOf(img, 50, 40, 60, 56))};
    };
    const auto [farOff, nearOff] = sides(off);
    const auto [farOn, nearOn] = sides(on);
    INFO("off: far " << farOff << " near " << nearOff << "   on: far " << farOn << " near " << nearOn);
    REQUIRE(nearOff > 0.001f);
    // With the shadow on, the far side is darker relative to the near side than it was without it. The second half is
    // what makes this a test of the shadow and not of the phase function.
    CHECK(farOn / nearOn < 0.8f * (farOff / nearOff));
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("a moving volume plays on the scene clock, and a seek renders the pixels play rendered",
          "[volume][gpu][grid-frames][adr3176]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    const std::filesystem::path dir = scratch("avgen_volume_medium_frames");
    const std::filesystem::path file = dir / "puff.f32";
    // Four frames: a blob that travels from the left of the box (frame 0) to the right (frame 3).
    constexpr int kFrames = 4;
    {
        std::vector<float> v;
        for (int f = 0; f < kFrames; ++f) {
            const float cx = -0.6f + 1.2f * static_cast<float>(f) / (kFrames - 1);
            for (int k = 0; k < kRes; ++k) {
                for (int j = 0; j < kRes; ++j) {
                    for (int i = 0; i < kRes; ++i) {
                        const glm::vec3 c = (glm::vec3(i, j, k) + 0.5f) / static_cast<float>(kRes) * 2.0f - 1.0f;
                        v.push_back(glm::length(c - glm::vec3(cx, 0.0f, 0.0f)) < 0.35f ? 1.0f : 0.0f);
                    }
                }
            }
        }
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char*>(v.data()), static_cast<std::streamsize>(v.size() * sizeof(float)));
    }
    scene::Scene s = emptyScene();
    addLight(s, {0.0f, 0.0f, -1.0f}, 6.0f);
    spatial::GridField g;
    g.name = "puff";
    g.mode = spatial::GridMode::Scalar;
    g.resolution = {kRes, kRes, kRes};
    g.boundsMin = glm::vec3(-1.0f);
    g.boundsMax = glm::vec3(1.0f);
    g.framesFile = file.string();
    g.frameCount = kFrames;
    g.frameRate = 4.0f; // frame f at t = f / 4
    REQUIRE(g.validate().has_value());
    REQUIRE(spatial::loadGridFrames(g, file).has_value());
    s.fields.grids.push_back(g);
    spatial::FieldSpec f;
    f.name = "puffDensity";
    f.kind = spatial::FieldKind::Grid;
    f.reference = "puff";
    s.fields.fields.push_back(f);
    Placed p;
    p.size = glm::vec3(20.0f);
    p.colour = {0.9f, 0.6f, 0.2f};
    p.density = 6.0f;
    p.grid = "puffDensity";
    place(s, p, "puff");

    rendering::SceneRenderer played(*ctx, shaders);
    REQUIRE(played.init().has_value());
    gpu::ImageF first;
    gpu::ImageF atMid;
    gpu::ImageF last;
    for (int k = 0; k <= 30; ++k) {
        const gpu::ImageF img = shot(played, s, k / 30.0, static_cast<std::uint64_t>(k));
        if (k == 0) {
            first = img;
        } else if (k == 13) {
            atMid = img;
        } else if (k == 30) {
            last = img;
        }
    }
    // The blob is left of centre at frame 0 and right of centre at the end.
    const float leftFirst = luma(meanOf(first, 30, 40, 44, 56));
    const float rightFirst = luma(meanOf(first, 52, 40, 66, 56));
    const float leftLast = luma(meanOf(last, 30, 40, 44, 56));
    const float rightLast = luma(meanOf(last, 52, 40, 66, 56));
    INFO("first " << leftFirst << " | " << rightFirst << "   last " << leftLast << " | " << rightLast);
    CHECK(leftFirst > rightFirst * 3.0f);
    CHECK(rightLast > leftLast * 3.0f);

    // A fresh renderer seeking straight to t = 13 / 30 renders the pixels play rendered there, byte for byte.
    rendering::SceneRenderer seeker(*ctx, shaders);
    REQUIRE(seeker.init().has_value());
    seeker.simulation().markDiscontinuity();
    const gpu::ImageF sought = shot(seeker, s, 13 / 30.0, 13);
    bool identical = true;
    for (std::uint32_t y = 0; y < kSize && identical; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            const glm::vec3 a = rgbAt(sought, x, y);
            const glm::vec3 b = rgbAt(atMid, x, y);
            if (a.r != b.r || a.g != b.g || a.b != b.b) {
                identical = false;
                break;
            }
        }
    }
    CHECK(identical);
    CHECK(ctx->errorCount() == 0);
    std::filesystem::remove_all(dir);
}

// [.perf]: a magnitude, so it runs by name under the lock, not in a plain run. Prints the volume march and composite
// cost at 1080p with one, then three, placed volumes (each a smoke ball), with the shadow off and on.
TEST_CASE("live shades the one nearest volume, with the tier's steps; an offline frame shades them all",
          "[volume][gpu][adr3191]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    scene::Scene s = emptyScene();
    addLight(s, {-1.0f, 0.0f, 0.0f}, 8.0f);
    addGrid(s, "plume", [](glm::vec3) { return 1.0f; });
    for (int i = 0; i < 3; ++i) {
        Placed p;
        p.centre = {static_cast<float>(i) * 12.0f - 12.0f, 0.0f, 0.0f};
        p.size = glm::vec3(8.0f);
        p.shadow = 1.0f;
        p.grid = "plumeDensity";
        place(s, p, "v" + std::to_string(i));
    }
    const auto statsFor = [&](rendering::QualityTier tier, bool deliverable) {
        renderer.setQualitySettings(rendering::QualitySettings::forTier(tier));
        renderer.setOfflineDeliverable(deliverable);
        (void)shot(renderer, s);
        return renderer.stats().volume;
    };
    const auto preview = statsFor(rendering::QualityTier::Preview, false);
    CHECK(preview.placedShaded == 0);
    CHECK(preview.placedShadowSteps == 0);
    const auto live = statsFor(rendering::QualityTier::Realtime, false);
    CHECK(live.placedShaded == 1);
    CHECK(live.placedShadowSteps == 2);
    const auto high = statsFor(rendering::QualityTier::High, false);
    CHECK(high.placedShaded == 1);
    CHECK(high.placedShadowSteps == 4);
    const auto offline = statsFor(rendering::QualityTier::Offline, false);
    CHECK(offline.placedShaded == 3);
    CHECK(offline.placedShadowSteps == 8);
    // A render job lifts the cap whatever its tier.
    const auto job = statsFor(rendering::QualityTier::High, true);
    CHECK(job.placedShaded == 3);
    CHECK(job.placedShadowSteps == 4);
    renderer.setOfflineDeliverable(false);
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("a placed volume's cost at 1080p, one and three", "[.perf][volume][gpu][adr3176]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    if (!renderer.timeline().available()) {
        SKIP("timestamp queries unavailable on this adapter");
    }
    const auto ms = [&](int count, float shadow, float emission) {
        scene::Scene s = emptyScene();
        s.environment.volumeSteps = 96;
        addLight(s, {-1.0f, -0.3f, -1.0f}, 6.0f);
        addGrid(s, "ball", [](glm::vec3 c) { return std::max(0.0f, 1.0f - glm::length(c)); });
        for (int i = 0; i < count; ++i) {
            Placed p;
            p.centre = {(static_cast<float>(i) - (static_cast<float>(count) - 1.0f) * 0.5f) * 14.0f, 0.0f, 0.0f};
            p.size = glm::vec3(16.0f);
            p.colour = {0.9f, 0.5f, 0.3f};
            p.density = 4.0f;
            p.shadow = shadow;
            p.emission = emission;
            p.grid = "ballDensity";
            place(s, p, "ball" + std::to_string(i));
        }
        double best = std::numeric_limits<double>::max();
        for (int attempt = 0; attempt < 4; ++attempt) {
            for (int k = 0; k < 20; ++k) {
                FrameTime time{};
                time.renderTime = k / 60.0;
                time.deltaTime = 1.0 / 60.0;
                time.frameIndex = static_cast<std::uint64_t>(k);
                REQUIRE(renderer.renderFrame(s, time, 1920, 1080).has_value());
            }
            if (attempt > 0) {
                best = std::min(best, renderer.stats().volume.volumeMs);
            }
        }
        return best;
    };
    renderer.setQualitySettings(rendering::QualitySettings::forTier(rendering::QualityTier::Offline)); // the full march
    const double one = ms(1, 0.0f, 0.0f);
    const double three = ms(3, 0.0f, 0.0f);
    const double oneShadow = ms(1, 1.0f, 0.0f);
    const double threeShadow = ms(3, 1.0f, 0.0f);
    // ADR-3191: the same, in live (the Realtime tier: 2 steps, one volume shaded) and at the High tier (4 steps).
    renderer.setQualitySettings(rendering::QualitySettings::forTier(rendering::QualityTier::Realtime));
    const double liveOneShadow = ms(1, 1.0f, 0.0f);
    const double liveThreeShadow = ms(3, 1.0f, 0.0f);
    renderer.setQualitySettings(rendering::QualitySettings::forTier(rendering::QualityTier::High));
    const double highThreeShadow = ms(3, 1.0f, 0.0f);
    std::printf("VOLUME COST 1080p, live: Realtime 1 shaded %.3f | Realtime 3 shaded (one shaded) %.3f | High 3 shaded "
                "(one shaded) %.3f\n", liveOneShadow, liveThreeShadow, highThreeShadow);
    std::printf("VOLUME COST 1080p (volume.march + composite, ms): 1 volume %.3f | 3 volumes %.3f | 1 shaded %.3f | "
                "3 shaded %.3f\n", one, three, oneShadow, threeShadow);
    CHECK(one >= 0.0);
    CHECK(ctx->errorCount() == 0);
}
