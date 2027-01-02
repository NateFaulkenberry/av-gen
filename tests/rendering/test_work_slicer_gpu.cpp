// ADR-3274: a frame whose passes are drawn in bands is the frame drawn whole, byte for byte, and a piece macOS did not
// run ends the frame there.
//
// The bands are forced (`WorkSlicer::forceRows`) at a size any GPU draws at once: nothing here is heavy, and the time
// rules have their own tests with no GPU (tests/unit/test_slice_plan.cpp).

#include "../support/dense_scene.hpp"
#include "../support/image_diff.hpp"
#include "app/engine.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "gpu/work_slicer.hpp"
#include "rendering/render_quality.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/scene.hpp"
#include "world/effects/effect_lights.hpp"
#include "world/effects/effect_registry.hpp"
#include "world/effects/effect_stack.hpp"
#include "world/effects/ribbon_frame.hpp"
#include "world/effects/shell_frame.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

std::unique_ptr<gpu::Context> makeContext() {
    log::init(log::Level::Warn);
    auto ctx = gpu::Context::create(gpu::ContextDesc{});
    if (!ctx) {
        SKIP("no GPU adapter available: " << ctx.error().message);
    }
    return std::move(*ctx);
}

// Shadows, ambient occlusion, a traced shape, fog, a cloud sea, defocus, motion blur, bloom and an echo: the frame's
// passes that read depth, history or their neighbours.
scene::Scene busyScene() {
    scene::Scene s = testing::denseEntityGrid(9);
    s.lights.front().castsShadow = true;
    s.environment.volumeDensity = 0.02f;
    s.environment.volumeSteps = 24;
    s.environment.volumeMaxDistance = 120.0f;
    s.clouds.sea.enabled = true;
    s.clouds.sea.base = -60.0f;
    s.clouds.sea.top = -10.0f;
    s.clouds.sea.coverage = 0.6f;
    s.clouds.extinction = 0.02f;
    s.clouds.steps = 32;
    s.clouds.lightSteps = 2;
    s.clouds.temporal = 0.5f;
    s.post.bloomEnabled = true;
    s.post.dofEnabled = true;
    s.post.motionBlurAmount = 0.8f;
    s.post.lens.aperture = 1.4f;
    s.temporal.echo.enabled = true;
    s.temporal.echo.frames = 3;
    s.temporal.echo.strength = 0.5f;
    return s;
}

// Everything that uploads, builds a resource or counts inside the scene pass's own draws, which bands encode again: a
// ribbon, a shield, mesh wire, particles in the pass and over the clouds, a refractive and a wired procedural, a glass
// entity, a glossy floor with screen-space reflections, cinematic water, a traced and a meshed shape, a blended box.
scene::Scene drawKindsScene() {
    scene::Scene s;
    s.environment.backgroundColor = {0.02f, 0.02f, 0.03f};
    s.environment.glossyReflections = true;
    s.camera.position = {0.0f, 2.0f, 9.0f};
    s.camera.target = {0.0f, 1.0f, 0.0f};
    scene::PunctualLight sun;
    sun.type = scene::PunctualLight::Type::Directional;
    sun.direction = glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f));
    sun.intensity = 2.5f;
    sun.castsShadow = true;
    s.addLight(sun);
    const scene::MeshId plane = s.addMesh(scene::makePlane(8.0f, 6));
    const scene::MeshId cube = s.addMesh(scene::makeCube(0.5f));
    {
        scene::Entity& floor = s.addEntity("floor", plane);
        floor.material.baseColor = {0.05f, 0.06f, 0.08f};
        floor.material.roughness = 0.05f;
    }
    const auto box = [&](const char* name, glm::vec3 at, glm::vec3 colour) -> scene::Entity& {
        scene::Entity& e = s.addEntity(name, cube);
        e.transform.position = at;
        e.material.baseColor = colour;
        return e;
    };
    box("block", {-3.0f, 0.5f, -1.0f}, {0.8f, 0.3f, 0.1f}).material.emissiveColor = {1.0f, 0.4f, 0.1f};
    {
        scene::Entity& glass = box("glass", {-1.2f, 0.8f, 2.0f}, {0.9f, 0.95f, 1.0f});
        glass.material.refraction.strength = 0.05f;
        glass.material.refraction.opacity = 0.1f;
        glass.material.refraction.thickness = 1.0f;
    }
    {
        scene::Entity& veil = box("veil", {1.6f, 0.9f, 2.5f}, {0.2f, 0.7f, 0.9f});
        veil.material.alphaMode = scene::AlphaMode::Blend;
        veil.material.opacity = 0.4f;
    }
    {
        scene::Entity& lake = s.addEntity("lake", cube);
        lake.transform.position = {3.2f, -0.15f, 1.0f};
        lake.transform.scale = {4.0f, 0.5f, 4.0f};
        lake.style = scene::MeshStyle::Water;
        lake.material.program = "lake";
        scene::WaterSurface w;
        w.program = "lake";
        w.settings.ssr = 0.8f;
        w.settings.reflectBlended = true;
        s.waters.push_back(w);
    }
    const auto cylinder = [&](const char* name, glm::vec3 at, std::uint64_t hash) {
        scene::ProceduralGeometry g;
        g.name = name;
        g.source.kind = scene::PrimitiveKind::Cylinder;
        g.source.radius = 0.5f;
        g.source.height = 2.0f;
        g.source.radialSegments = 20;
        g.source.heightSegments = 3;
        scene::InstanceRecord rec{};
        rec.position = {at.x, at.y, at.z, 1.0f};
        rec.rotation = {0.0f, 0.0f, 0.0f, 1.0f};
        rec.scale = {1.0f, 1.0f, 1.0f, 0.0f};
        rec.random = {0.5f, 0.5f, 0.5f, 0.5f};
        rec.color = {1.0f, 1.0f, 1.0f, 0.0f};
        rec.emissive = {1.0f, 1.0f, 1.0f, 0.0f};
        g.instances = {rec};
        g.structureVersion = 1;
        g.meshHash = hash;
        return g;
    };
    auto crystal = cylinder("crystal", {0.3f, 0.2f, 1.5f}, 12);
    crystal.material.baseColor = {0.1f, 0.2f, 0.9f};
    crystal.material.refraction.strength = 0.03f;
    crystal.material.refraction.opacity = 0.1f;
    crystal.material.refraction.thickness = 2.0f;
    s.procedurals.push_back(crystal);
    auto wired = cylinder("wired", {-2.0f, 0.4f, -2.0f}, 13);
    wired.material.wire.mode = 2.0f;
    s.procedurals.push_back(wired);
    s.meshWire.targets = {"floor"};
    s.meshWire.intensity = 2.0f;
    s.meshWire.reveal = 1.0f;
    s.meshWire.minPixels = 0.0f;
    for (const bool meshed : {false, true}) {
        scene::SdfObject o;
        o.name = meshed ? "meshed" : "traced";
        o.tree.root.kind = spatial::SdfNodeKind::Sphere;
        o.tree.root.radius = 0.6f;
        o.transform.position = {meshed ? 2.6f : 0.8f, 2.2f, -1.5f};
        o.boundsMin = glm::vec3(-0.9f);
        o.boundsMax = glm::vec3(0.9f);
        if (meshed) {
            o.renderMode = scene::SdfRenderMode::Mesh;
            o.resolution = 16;
            REQUIRE(o.rebuild());
        }
        s.sdfs.push_back(o);
    }
    for (const bool over : {false, true}) {
        scene::ParticleSystem p;
        p.name = over ? "over" : "in";
        p.capacity = 4096;
        p.spawnRate = 3000.0f;
        p.position = {over ? 2.0f : -2.0f, 1.5f, 0.0f};
        p.sizeStart = 0.08f;
        p.overClouds = over;
        s.particles.push_back(p);
    }
    std::vector<world::RibbonPoint> points;
    for (int i = 0; i <= 8; ++i) {
        world::RibbonPoint p;
        p.position = glm::vec3(-4.0f + static_cast<float>(i), 2.8f, -2.0f);
        p.width = 0.4f;
        p.color = glm::vec3(0.3f, 1.0f, 0.6f);
        p.opacity = 1.0f;
        points.push_back(p);
    }
    std::vector<world::RibbonPoint> filtered, dense;
    world::RibbonSink sink(s.ribbons, filtered, dense);
    REQUIRE(sink.appendStrip(points, 1, world::RibbonStyle{}) == world::RibbonFit::Written);

    world::EffectInstance shield = world::makeEffect(world::EffectKind::EnergyShield, "shield");
    shield.id = "shield";
    shield.owner = world::EffectOwner::world();
    shield.activation = world::Activation::Always;
    shield.timing = world::Timing{};
    shield.values.setFloat("energyShield/radius", 2.0f);
    const std::vector<world::EffectInstance> effects{shield};
    world::EffectContext ec;
    ec.seconds = 2.0;
    ec.cameraPosition = s.camera.position;
    std::vector<world::EffectStatus> status(1, world::EffectStatus::Dormant);
    std::vector<std::string> said(1);
    world::EffectLightFrame lights;
    world::buildShellFrame(effects, ec, s.shells, lights, {}, status, said);
    REQUIRE_FALSE(s.shells.empty());
    return s;
}

} // namespace

TEST_CASE("draws that upload or count for themselves are the same in bands", "[gpu][renderer][slices][adr3274]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    constexpr std::uint32_t W = 320, H = 180;
    scene::Scene s = drawKindsScene();
    rendering::SceneRenderer whole(*ctx, shaders);
    rendering::SceneRenderer banded(*ctx, shaders);
    REQUIRE(whole.init().has_value());
    REQUIRE(banded.init().has_value());
    for (rendering::SceneRenderer* r : {&whole, &banded}) {
        r->setQuality(rendering::QualityTier::Offline);
        rendering::QualitySettings q = r->qualitySettings();
        q.refraction = true;
        q.glossySsr = true;
        q.waterBlendedReflection = true;
        r->setQualitySettings(q);
    }
    banded.setSplitSubmissions(true);
    banded.slicer().forceRows(gpu::kBandRowStep);
    for (std::uint64_t f = 0; f < 6; ++f) {
        FrameTime t{};
        t.renderTime = 1.0 + static_cast<double>(f) / 30.0;
        t.deltaTime = 1.0 / 30.0;
        t.frameIndex = 30 + f;
        auto a = whole.renderToImage(s, t, W, H);
        auto b = banded.renderToImage(s, t, W, H);
        REQUIRE(a.has_value());
        REQUIRE(b.has_value());
        const auto diff = testing::byteDiff(a->rgba, b->rgba);
        INFO("frame " << f << ": " << diff.describe());
        CHECK(diff.identical());
        CHECK(banded.slicer().stats().slicedPasses > 8);
        const auto& x = whole.stats();
        const auto& y = banded.stats();
        CHECK(y.drawCalls == x.drawCalls);
        CHECK(y.triangles == x.triangles);
        CHECK(y.geometry.camera.draws == x.geometry.camera.draws);
        CHECK(y.geometry.depth.draws == x.geometry.depth.draws);
        CHECK(y.geometry.shadow.draws == x.geometry.shadow.draws);
        CHECK(y.waterBlendedCopyDraws == x.waterBlendedCopyDraws);
        // and every kind was in the frame
        CHECK(x.waterBlendedCopyDraws > 0);
        CHECK(x.sdf.raymarchObjects == 1);
        CHECK(x.sdf.meshObjects == 1);
        CHECK(whole.ribbons().stats().draws > 0);
        CHECK(whole.shells().stats().draws > 0);
    }
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("a frame drawn in bands is the frame drawn whole", "[gpu][renderer][slices][adr3274]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const auto tier = GENERATE(rendering::QualityTier::Realtime, rendering::QualityTier::Offline);
    constexpr std::uint32_t W = 256, H = 144;
    scene::Scene s = busyScene();
    rendering::SceneRenderer whole(*ctx, shaders);
    rendering::SceneRenderer banded(*ctx, shaders);
    REQUIRE(whole.init().has_value());
    REQUIRE(banded.init().has_value());
    whole.setQuality(tier);
    banded.setQuality(tier);
    banded.setSplitSubmissions(true);
    banded.slicer().forceRows(gpu::kBandRowStep); // not a divisor of every target: the last band is short
    for (std::uint64_t f = 0; f < 5; ++f) {
        s.entities[40].transform.position.x += 0.2f;
        FrameTime t{};
        t.renderTime = 1.0 + static_cast<double>(f) / 30.0;
        t.deltaTime = 1.0 / 30.0;
        t.frameIndex = 30 + f;
        auto a = whole.renderToImageFloat(s, t, W, H);
        auto b = banded.renderToImageFloat(s, t, W, H);
        REQUIRE(a.has_value());
        REQUIRE(b.has_value());
        const auto bytes = [](const gpu::ImageF& i) {
            return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(i.rgba.data()),
                                                 i.rgba.size() * sizeof(float));
        };
        const auto diff = testing::byteDiff(bytes(*a), bytes(*b));
        INFO("frame " << f << ": " << diff.describe());
        CHECK(diff.identical());
        CHECK(banded.slicer().stats().slicedPasses > 8);
        // a pass drawn in bands is still one pass in the counters
        CHECK(banded.stats().drawCalls == whole.stats().drawCalls);
        CHECK(banded.stats().geometry.camera.triangles == whole.stats().geometry.camera.triangles);
    }
    CHECK(ctx->errorCount() == 0);
}

// Screen derivatives are where a band can differ: `fwidth` came out unlike the whole pass's when a band ended off a
// multiple of 32 rows. Every effect that draws its own geometry, one at a time, on the picture before tone mapping.
namespace {

// The effects that draw geometry of their own. Seventeen of them take over four minutes, so they are shared out among several
// cases; `EFFECT_BANDS_CASE` notes what each one draws, and the last case fails if one is in none of them, or in two.
constexpr world::EffectKind kOwnGeometry[] = {
    world::EffectKind::Trail,         world::EffectKind::EnergyShield, world::EffectKind::Portal,
    world::EffectKind::Plasma,        world::EffectKind::ForceField,   world::EffectKind::ChargeUp,
    world::EffectKind::LightBeam,     world::EffectKind::Halo,         world::EffectKind::Bubble,
    world::EffectKind::RealityTear,   world::EffectKind::Lightning,    world::EffectKind::Arc,
    world::EffectKind::ElectricField, world::EffectKind::Discharge,    world::EffectKind::Shockwave,
    world::EffectKind::Ripple,        world::EffectKind::GroundPulse};

std::vector<world::EffectKind>& sharedOut() {
    static std::vector<world::EffectKind> kinds;
    return kinds;
}

bool share(std::initializer_list<world::EffectKind> kinds) {
    sharedOut().insert(sharedOut().end(), kinds);
    return true;
}

void checkOwnGeometry(std::initializer_list<world::EffectKind> kinds) {
    using K = world::EffectKind;
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    world::reportShellLinearDepth(true);
    constexpr const char* kStage = R"({ "format": "avgen-scene", "version": 1, "name": "bands-kinds",
  "camera": { "mode": 1, "position": [0.0, 12.0, 26.0], "target": [0.0, 4.0, 0.0], "fov": 50.0, "orbitSpeed": 0.0 },
  "environment": { "background": [0.01, 0.014, 0.03], "fogColor": [0.02, 0.03, 0.06], "volumeDensity": 0.0067, "volumeMaxDistance": 0.0 },
  "nodes": [ { "kind": "orb", "name": "craft", "position": [0, 6, 0], "scale": [1.2, 0.5, 1.2] },
             { "kind": "orb", "name": "floor", "position": [0, -0.6, 0], "scale": [30.0, 0.15, 30.0] } ],
  "entities": [ { "name": "craft", "node": "craft", "seed": 7,
                  "behaviors": [ { "kind": "orbit", "radius": 10.0, "rate": 30.0, "authority": "simulation" } ] } ] })";
    for (const K kind : kinds) {
        const std::string key = world::effectSchema(kind)->key;
        world::EffectInstance e = world::makeEffect(kind, key);
        e.id = "one";
        const bool free = kind == K::Lightning || kind == K::GroundPulse;
        e.owner = free ? world::EffectOwner::world() : world::EffectOwner::entity("craft");
        e.wave.source.kind = free ? world::SourceKind::World : world::SourceKind::Owner;
        if (kind == K::Arc) {
            e.wave.hasTarget = true;
            e.wave.target.kind = world::SourceKind::World;
        }
        if (e.activation == world::Activation::Trigger) {
            e.timing.trigger.source = world::TriggerSource::Repeat;
            e.timing.trigger.period = 10.0;
            e.timing.trigger.phase = 1.95;
        } else {
            e.activation = world::Activation::Always;
        }
        if (kind == K::GroundPulse) {
            e.timing.repeatSeconds = 3.0;
        }
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.setCompositionJson(nlohmann::json::parse(kStage)).has_value());
        INFO(key);
        REQUIRE(engine.setEffects({e}).has_value());
        engine.setViewport(640, 360);
        engine.seekSeconds(2.0);
        engine.update(FrameTime{2.0 + 1.0 / 60.0, 1.0 / 60.0, 121});
        const world::EffectStatus status = engine.effectStatus("one");
        INFO("status " << world::effectStatusName(status) << " " << engine.effectStatusReason("one"));
        CHECK((status == world::EffectStatus::Drawn || status == world::EffectStatus::Partial));
        const auto draw = [&](std::uint32_t rows) {
            rendering::SceneRenderer r(*ctx, shaders);
            REQUIRE(r.init().has_value());
            r.setQuality(rendering::QualityTier::Offline);
            if (rows != 0) {
                r.setSplitSubmissions(true);
                r.slicer().forceRows(rows);
            }
            auto image = r.renderToImageFloat(engine.scene(), FrameTime{2.0, 1.0 / 60.0, 121}, 640, 360);
            REQUIRE(image.has_value());
            return std::move(image->rgba);
        };
        const std::vector<float> whole = draw(0);
        for (const std::uint32_t steps : {1u, 2u, 3u, 4u}) {
            const std::vector<float> bands = draw(steps * gpu::kBandRowStep);
            REQUIRE(bands.size() == whole.size());
            std::size_t differ = 0;
            for (std::size_t i = 0; i < whole.size(); ++i) {
                differ += std::memcmp(&whole[i], &bands[i], sizeof(float)) != 0 ? 1u : 0u;
            }
            INFO(steps * gpu::kBandRowStep << " rows a band");
            CHECK(differ == 0);
        }
    }
    CHECK(ctx->errorCount() == 0);
}

} // namespace

#define EFFECT_BANDS_CASE(id, name, ...)                                                                             \
    const bool shared##id = share({__VA_ARGS__});                                                                    \
    TEST_CASE("an effect's own geometry is the same in bands: " name, "[gpu][renderer][slices][effects][adr3274]") { \
        checkOwnGeometry({__VA_ARGS__});                                                                             \
    }

using Kind = world::EffectKind;
EFFECT_BANDS_CASE(A, "trail, shield, portal", Kind::Trail, Kind::EnergyShield, Kind::Portal)
EFFECT_BANDS_CASE(B, "plasma, force field, charge", Kind::Plasma, Kind::ForceField, Kind::ChargeUp)
EFFECT_BANDS_CASE(C, "beam, halo, bubble", Kind::LightBeam, Kind::Halo, Kind::Bubble)
EFFECT_BANDS_CASE(D, "tear, lightning, arc", Kind::RealityTear, Kind::Lightning, Kind::Arc)
EFFECT_BANDS_CASE(E, "electric field, discharge", Kind::ElectricField, Kind::Discharge)
EFFECT_BANDS_CASE(F, "shockwave, ripple, ground pulse", Kind::Shockwave, Kind::Ripple, Kind::GroundPulse)
#undef EFFECT_BANDS_CASE

TEST_CASE("every effect with geometry of its own is drawn in bands by one case", "[slices][effects][adr3274]") {
    STATIC_REQUIRE(std::size(kOwnGeometry) == 17);
    for (const Kind kind : kOwnGeometry) {
        INFO(world::effectSchema(kind)->key);
        CHECK(std::ranges::count(sharedOut(), kind) == 1);
    }
    CHECK(sharedOut().size() == std::size(kOwnGeometry));
}

TEST_CASE("the example projects draw the same in bands", "[gpu][renderer][slices][examples][adr3274]") {
#ifndef AVGEN_SOURCE_DIR
    SKIP("AVGEN_SOURCE_DIR not defined");
#else
    const std::string project = GENERATE(as<std::string>{}, "chamber/chamber.json", "hyperspace/hyperspace.json",
                                         "temple/temple.json", "helix/helix.json", "constellation/constellation.json",
                                         "gpu-regression/echo-field.json", "gpu-regression/endless-meadow.json",
                                         "gpu-regression/mycelium.json");
    const fs::path file = fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures" / project;
    if (!fs::exists(file)) {
        SKIP(project << " is not here");
    }
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadProject(file).has_value());
    rendering::SceneRenderer whole(*ctx, shaders);
    rendering::SceneRenderer banded(*ctx, shaders);
    REQUIRE(whole.init().has_value());
    REQUIRE(banded.init().has_value());
    banded.setSplitSubmissions(true);
    banded.slicer().forceRows(gpu::kBandRowStep);
    FixedStepClock clock(30.0);
    engine.seekSeconds(4.0);
    constexpr std::uint32_t W = 320, H = 180;
    engine.setViewport(W, H);
    for (int f = 0; f < 4; ++f) {
        const FrameTime t = engine.tick(clock);
        engine.update(t);
        const rendering::ShaderFrameInputs inputs{&engine.shaderLayers(),
                                                  engine.hasFrame() ? &engine.latestFrame() : nullptr, engine.barPhase(), &engine.waveform()};
        auto a = whole.renderToImage(engine.scene(), t, W, H, &inputs);
        auto b = banded.renderToImage(engine.scene(), t, W, H, &inputs);
        REQUIRE(a.has_value());
        REQUIRE(b.has_value());
        const auto diff = testing::byteDiff(a->rgba, b->rgba);
        INFO(project << ", frame " << f << ": " << diff.describe());
        CHECK(diff.identical());
    }
    CHECK(ctx->errorCount() == 0);
#endif
}

TEST_CASE("a cheap frame is drawn whole once its passes are known", "[gpu][renderer][slices][adr3274]") {
    auto ctx = makeContext();
    if (!ctx->capabilities().timestampQuery) {
        SKIP("no GPU timestamps");
    }
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    renderer.setSplitSubmissions(true);
    renderer.slicer().forceRows(0); // this case is about the rule, so AVGEN_SLICE_ROWS does not apply to it
    const scene::Scene s = testing::denseEntityGrid(9);
    std::uint32_t last = 1000;
    for (std::uint64_t f = 0; f < 6; ++f) {
        FrameTime t{};
        t.renderTime = static_cast<double>(f) / 30.0;
        t.frameIndex = f;
        REQUIRE(renderer.renderToImage(s, t, 640, 360).has_value());
        last = renderer.slicer().stats().bands;
    }
    CHECK(last == 0);
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("a frame with a measuring budget stops when it is spent, and the next goes on", "[gpu][renderer][slices][adr1805]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const scene::Scene s = drawKindsScene();
    const auto made = [&](double budgetMs) {
        auto r = std::make_unique<rendering::SceneRenderer>(*ctx, shaders);
        REQUIRE(r->init().has_value());
        r->setSplitSubmissions(true);
        r->slicer().forceRows(0);
        r->slicer().setMeasureBudget(budgetMs);
        return r;
    };
    const auto draw = [&](rendering::SceneRenderer& r) {
        FrameTime t{};
        t.renderTime = 1.0;
        REQUIRE(r.renderToImage(s, t, 960, 540).has_value());
        return r.slicer().stats();
    };
    auto inOne = made(0.0);
    const auto all = draw(*inOne);
    REQUIRE_FALSE(inOne->slicer().paused());
    REQUIRE(all.slicedPasses > 8);

    auto spread = made(0.001); // any band spends it, so no frame measures past the first pass that needs a second one
    int frames = 0;
    std::uint32_t most = 0;
    do {
        REQUIRE(++frames < 400);
        most = std::max(most, draw(*spread).slicedPasses);
    } while (spread->slicer().paused());
    INFO(all.slicedPasses << " passes and " << all.waits << " waits in one frame; spread, " << frames << " frames of at most " << most);
    CHECK(frames > 8);
    CHECK(most < all.slicedPasses / 2);
    CHECK(draw(*spread).slicedPasses <= 1); // everything is known: a pass at the edge of a limit may still be cut
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("a size not drawn before starts with a thin band, and only the first time", "[gpu][renderer][slices][adr3274]") {
    auto ctx = makeContext();
    if (!ctx->capabilities().timestampQuery) {
        SKIP("no GPU timestamps");
    }
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    renderer.setSplitSubmissions(true);
    renderer.slicer().forceRows(0);
    const scene::Scene s = testing::denseEntityGrid(9);
    std::uint64_t f = 0;
    const auto frames = [&](std::uint32_t w, std::uint32_t h) {
        std::vector<std::uint32_t> cut;
        for (int i = 0; i < 6; ++i, ++f) {
            FrameTime t{};
            t.renderTime = static_cast<double>(f) / 30.0;
            t.frameIndex = f;
            REQUIRE(renderer.renderToImage(s, t, w, h).has_value());
            cut.push_back(renderer.slicer().stats().slicedPasses);
        }
        return cut;
    };
    const auto small = frames(640, 360);
    REQUIRE(small.front() > 0);
    REQUIRE(small.back() == 0); // known, and cheap
    const auto large = frames(1920, 1080);
    CHECK(large.front() > 0);
    CHECK(large.back() == 0);
    const auto again = frames(640, 360);
    CHECK(again.front() == 0); // still known
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("a fog is measured again after an edit or a cut, and in a show only after an edit", "[gpu][renderer][slices][adr3386]") {
    auto ctx = makeContext();
    if (!ctx->capabilities().timestampQuery) {
        SKIP("no GPU timestamps");
    }
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    scene::Scene s = busyScene();
    std::uint64_t f = 0;
    const auto pieces = [&](rendering::SceneRenderer& r) {
        FrameTime t{};
        t.renderTime = static_cast<double>(f) / 30.0;
        t.frameIndex = f++;
        REQUIRE(r.renderToImage(s, t, 640, 360).has_value());
        return r.slicer().stats().slicedPasses;
    };
    for (const bool window : {false, true}) {
        CAPTURE(window);
        rendering::SceneRenderer renderer(*ctx, shaders);
        REQUIRE(renderer.init().has_value());
        renderer.setSplitSubmissions(true);
        renderer.setLiveMarchTiming(window);
        renderer.slicer().forceRows(0);
        rendering::SceneRenderer::WorkContext context{};
        renderer.setWorkContext(context);
        for (int i = 0; i < 6; ++i) {
            static_cast<void>(pieces(renderer));
        }
        REQUIRE(pieces(renderer) == 0);
        ++s.camera.cutSerial;
        CHECK(pieces(renderer) > 0);
        CHECK(pieces(renderer) == 0); // once
        if (!window) {
            continue;
        }
        context.show = true;
        renderer.setWorkContext(context);
        ++s.camera.cutSerial;
        CHECK(pieces(renderer) == 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(550)); // the pace a change that goes on is held to
        CHECK(pieces(renderer) == 0);
        ++context.edits;
        renderer.setWorkContext(context);
        CHECK(pieces(renderer) > 0);
        CHECK(pieces(renderer) == 0);
    }
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("a frame after a cut is the picture it was without the slicer", "[gpu][renderer][slices][adr3386]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const auto draw = [&](bool slices) {
        rendering::SceneRenderer r(*ctx, shaders);
        REQUIRE(r.init().has_value());
        r.setQuality(rendering::QualityTier::Offline);
        r.setSplitSubmissions(slices);
        r.slicer().forceRows(0);
        scene::Scene s = busyScene();
        std::vector<float> last;
        for (std::uint64_t f = 0; f < 5; ++f) {
            s.camera.cutSerial = f < 3 ? 0 : 1;
            auto image = r.renderToImageFloat(s, FrameTime{static_cast<double>(f) / 30.0, 1.0 / 30.0, f}, 640, 360);
            REQUIRE(image.has_value());
            if (f == 3) {
                CHECK((r.slicer().stats().slicedPasses > 0) == slices);
                last = std::move(image->rgba);
            }
        }
        return last;
    };
    const std::vector<float> with = draw(true);
    const std::vector<float> without = draw(false);
    REQUIRE(with.size() == without.size());
    CHECK(std::memcmp(with.data(), without.data(), with.size() * sizeof(float)) == 0);
}

TEST_CASE("a frame that loses a piece sends nothing after it, in whichever world the piece was", "[gpu][slices][portal][adr3274]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    constexpr std::uint32_t W = 640, H = 360; // large enough for unmeasured passes to be waited for
    scene::Scene here = testing::denseEntityGrid(5);
    scene::Scene there = testing::denseEntityGrid(3);
    scene::Scene third = testing::denseEntityGrid(2);
    struct Case {
        const char* what;
        bool portal, nested, crossed;
    };
    const Case c = GENERATE(Case{"no portal", false, false, false}, Case{"a portal", true, false, false},
                            Case{"a portal in a portal", true, true, false}, Case{"a crossed portal", true, false, true},
                            Case{"a crossed portal to a portal", true, true, true});
    CAPTURE(c.what);
    here.portal.world = c.portal ? &there : nullptr;
    here.portal.crossed = c.crossed;
    there.portal.world = c.nested ? &third : nullptr;

    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    REQUIRE(renderer.resize(W, H).has_value());
    renderer.setSplitSubmissions(true);
    renderer.slicer().forceRows(0);
    // The innermost world is drawn first, so the frame's first pieces are its own.
    std::uint64_t atLoss = 0;
    int pieces = 0;
    ctx->setLosePieceForTest([&](std::string_view) {
        if (++pieces != 2) {
            return false;
        }
        atLoss = ctx->submissions();
        return true;
    });
    wgpu::TextureDescriptor td{};
    td.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc;
    td.size = {W, H, 1};
    td.format = wgpu::TextureFormat::RGBA8Unorm;
    const wgpu::Texture texture = ctx->device().CreateTexture(&td);
    const gpu::TargetView target{.view = texture.CreateView(), .format = td.format, .width = W, .height = H};
    FrameTime t{};
    wgpu::CommandEncoder encoder = ctx->device().CreateCommandEncoder();
    REQUIRE(renderer.render(encoder, here, t, target).has_value()); // the caller asks `stoppedWork()`
    REQUIRE(atLoss > 0);
    CHECK(pieces == 2);
    CHECK(ctx->submissions() == atLoss);
    CHECK_FALSE(renderer.stoppedWork().empty());

    // Only that frame: the next one is drawn whole.
    ctx->setLosePieceForTest({});
    t.frameIndex = 1;
    t.renderTime = 1.0 / 30.0;
    encoder = ctx->device().CreateCommandEncoder();
    REQUIRE(renderer.render(encoder, here, t, target).has_value());
    CHECK(renderer.stoppedWork().empty());
    CHECK(ctx->submissions() > atLoss);
    ctx->clearErrors();
}

TEST_CASE("a waited piece says whether it ran", "[gpu][slices][adr3274]") {
    auto ctx = makeContext();
    wgpu::CommandEncoder encoder = ctx->device().CreateCommandEncoder();
    const auto run = ctx->runChecked(encoder, "piece");
    CHECK(run.ran);
    CHECK(run.ms >= 0.0);
    CHECK(ctx->stillRuns());
    CHECK_FALSE(ctx->underPressure());
}

TEST_CASE("the window and a render beside it answer for their own buffers", "[gpu][slices][adr3274]") {
    auto ctx = makeContext();
    const auto lose = [&](gpu::WorkDomain domain, const char* label) {
        const gpu::WorkScope scope(*ctx, domain);
        wgpu::CommandEncoder e = ctx->device().CreateCommandEncoder();
        wgpu::CommandBuffer never = ctx->finishStamped(e, label); // never submitted: a discarded buffer
    };
    lose(gpu::WorkDomain::Window, "window scene");
    {
        const gpu::WorkScope render(*ctx, gpu::WorkDomain::Render);
        CHECK(ctx->verifyLedgerNow().empty()); // the window's loss is not the render's
    }
    {
        const gpu::WorkScope window(*ctx, gpu::WorkDomain::Window);
        CHECK(ctx->verifyLedgerNow() == "window scene");
        ctx->reportNotExecuted("window frame");
    }
    CHECK(ctx->windowAborts() == 1);
    CHECK(ctx->renderAborts() == 0);
    CHECK(ctx->underPressure());
    CHECK(ctx->stillRuns()); // so a render may start, in smaller pieces
    gpu::WorkSlicer slicer(*ctx);
    CHECK(slicer.tuning().targetMs == 0.5 * gpu::SliceTuning::render().targetMs);
    {
        const gpu::WorkScope render(*ctx, gpu::WorkDomain::Render);
        ctx->reportNotExecuted("render piece");
    }
    CHECK(ctx->renderAborts() == 1);
    CHECK(ctx->errorCount() == 2);
    ctx->clearErrors();
}
