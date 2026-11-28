// Procedural geometry on the GPU (ADR-023): instanced draws from InstanceRecords, the deformer
// stack in the vertex shader, determinism, the shared PBR fragment, and distance fog.
// Instances and mesh hashes are filled by local helpers so these tests do not depend on the
// CPU-side distribution/rebuild code; the source mesh itself comes from scene::makeSourceMesh.
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/pipeline_compile.hpp"
#include "gpu/readback.hpp"
#include "gpu/resource_stats.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

using namespace avgen;

namespace {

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

gpu::ShaderLibrary makeShaders(gpu::Context& ctx) {
    return gpu::ShaderLibrary(ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
}

// Deterministic per-instance random in [0, 1) (test-local; any stable hash will do here).
float testRandom(std::uint32_t index, std::uint32_t channel) {
    std::uint32_t h = index * 0x9E3779B1u ^ (channel + 1u) * 0x85EBCA77u;
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    return static_cast<float>(h >> 8) / 16777216.0f;
}

// The first `count` cells of a grid of `columns` per row on XZ, centred on the origin; every
// instance upright, unit scale, white multipliers.
std::vector<scene::InstanceRecord> gridInstances(int count, int columns, float spacing) {
    std::vector<scene::InstanceRecord> out;
    out.reserve(static_cast<std::size_t>(count));
    const int rows = std::max(1, (count + columns - 1) / columns);
    for (int i = 0; i < count; ++i) {
        const int col = i % columns;
        const int row = i / columns;
        const float x = (static_cast<float>(col) - static_cast<float>(columns - 1) * 0.5f) * spacing;
        const float z = (static_cast<float>(row) - static_cast<float>(rows - 1) * 0.5f) * spacing;
        scene::InstanceRecord r{};
        r.position = {x, 0.0f, z, 1.0f};
        r.rotation = {0.0f, 0.0f, 0.0f, 1.0f};
        r.scale = {1.0f, 1.0f, 1.0f, count > 1 ? static_cast<float>(i) / static_cast<float>(count - 1) : 0.0f};
        const auto id = static_cast<std::uint32_t>(i);
        r.random = {testRandom(id, 0), testRandom(id, 1), testRandom(id, 2), testRandom(id, 3)};
        r.color = {1.0f, 1.0f, 1.0f, static_cast<float>(i)};
        r.emissive = {1.0f, 1.0f, 1.0f, 0.0f};
        out.push_back(r);
    }
    return out;
}

std::uint64_t specHash(const scene::SourceSpec& s) {
    std::uint64_t h = 0xC0FFEE1234ull;
    auto mix = [&](std::uint64_t v) { h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2); };
    mix(static_cast<std::uint64_t>(s.kind));
    mix(static_cast<std::uint64_t>(s.radius * 1000.0f));
    mix(static_cast<std::uint64_t>(s.height * 1000.0f));
    mix(static_cast<std::uint64_t>(s.radialSegments));
    mix(static_cast<std::uint64_t>(s.heightSegments));
    mix(static_cast<std::uint64_t>(s.size.x * 1000.0f));
    return h == 0 ? 1 : h;
}

// A field of thin cylinders ("columns") with `count` instances.
scene::ProceduralGeometry columns(int count, int perRow = 16, float spacing = 0.8f) {
    scene::ProceduralGeometry g;
    g.name = "columns";
    g.source.kind = scene::PrimitiveKind::Cylinder;
    g.source.radius = 0.25f;
    g.source.height = 2.0f;
    g.source.radialSegments = 12;
    g.source.heightSegments = 4;
    g.instances = gridInstances(count, perRow, spacing);
    g.structureVersion = 1;
    g.meshHash = specHash(g.source);
    g.material.baseColor = {0.85f, 0.7f, 0.55f};
    g.material.emissiveIntensity = 0.0f;
    g.material.roughness = 0.6f;
    return g;
}

scene::Scene columnScene(int count) {
    scene::Scene s;
    s.environment.backgroundColor = {0.0f, 0.0f, 0.0f};
    s.environment.showSkybox = false;
    s.camera.position = {0.0f, 7.0f, 14.0f};
    s.camera.target = {0.0f, 0.0f, 0.0f};
    scene::PunctualLight key;
    key.direction = glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f));
    key.intensity = 3.0f;
    s.addLight(key);
    s.procedurals.push_back(columns(count));
    return s;
}

struct Coverage {
    int pixels = 0;
    int minX = 1 << 30, minY = 1 << 30, maxX = -1, maxY = -1;
};

// Pixels brighter than the (black) background and their bounding box.
Coverage coverage(const gpu::Image8& img) {
    Coverage c;
    for (std::uint32_t y = 0; y < img.height; ++y) {
        for (std::uint32_t x = 0; x < img.width; ++x) {
            const auto* p = img.pixel(x, y);
            if (p[0] + p[1] + p[2] > 15) {
                ++c.pixels;
                c.minX = std::min(c.minX, static_cast<int>(x));
                c.maxX = std::max(c.maxX, static_cast<int>(x));
                c.minY = std::min(c.minY, static_cast<int>(y));
                c.maxY = std::max(c.maxY, static_cast<int>(y));
            }
        }
    }
    return c;
}

gpu::Image8 renderOnce(gpu::Context& ctx, const scene::Scene& s, double time, std::uint32_t w = 256, std::uint32_t h = 256) {
    auto shaders = makeShaders(ctx);
    rendering::SceneRenderer renderer(ctx, shaders);
    REQUIRE(renderer.init().has_value());
    FrameTime t{};
    t.renderTime = time;
    auto img = renderer.renderToImage(s, t, w, h);
    REQUIRE(img.has_value());
    return *img;
}

scene::Deformer twist(float amount, scene::DeformSpace space) {
    scene::Deformer d;
    d.kind = scene::DeformerKind::Twist;
    d.space = space;
    d.amount = amount;
    d.axis = {0.0f, 1.0f, 0.0f};
    return d;
}

} // namespace

TEST_CASE("Procedural alpha cutouts do not occlude the geometry behind them",
          "[gpu][procedural][stylized][depth]") {
    auto context = makeContext();
    auto scene = columnScene(1);
    scene.camera.position = {0.0f, 1.0f, 8.0f};
    scene.camera.target = {0.0f, 1.0f, 0.0f};
    scene.procedurals[0].instances = gridInstances(1, 1, 1.0f);
    scene.procedurals[0].material.unlit = true;
    scene.procedurals[0].material.baseColor = {0.8f, 0.15f, 0.05f};
    const auto unobstructed = renderOnce(*context, scene, 0.0, 96, 96);
    scene::TextureData transparent;
    transparent.name = "transparent";
    transparent.width = transparent.height = 1;
    transparent.data = {255, 255, 255, 0};
    auto foreground = columns(1, 1);
    foreground.name = "cutout";
    foreground.instances[0].position.z = 3.0f;
    foreground.material.alphaMode = scene::AlphaMode::Mask;
    foreground.material.baseColorTexture.texture = scene.addTexture(std::move(transparent));
    scene.procedurals.push_back(std::move(foreground));
    const auto masked = renderOnce(*context, scene, 0.0, 96, 96);
    CHECK(gpu::hashImage(unobstructed) == gpu::hashImage(masked));
    CHECK(coverage(masked).pixels > 40);
    CHECK(context->errorCount() == 0);
}

TEST_CASE("A program-cut procedural does not occlude the geometry behind it (ADR-1371)",
          "[gpu][procedural][depth][adr1371]") {
    // The same cutout as above, made by a material program's opacity instead of a texture: the lit pass discarded
    // it, the depth prepass kept its depth, and the column behind showed the cleared colour through the hole.
    auto context = makeContext();
    auto scene = columnScene(1);
    scene.camera.position = {0.0f, 1.0f, 8.0f};
    scene.camera.target = {0.0f, 1.0f, 0.0f};
    scene.procedurals[0].instances = gridInstances(1, 1, 1.0f);
    scene.procedurals[0].material.unlit = true;
    scene.procedurals[0].material.baseColor = {0.8f, 0.15f, 0.05f};
    const auto unobstructed = renderOnce(*context, scene, 0.0, 96, 96);

    scene::MaterialProgram cut;
    cut.name = "cut";
    scene::MaterialOp zero;
    zero.kind = scene::MaterialOpKind::Constant;
    zero.dst = 0;
    zero.constant = glm::vec4(0.0f);
    cut.ops = {zero};
    cut.opacityRegister = 0;
    scene.materialPrograms.push_back(cut);
    auto foreground = columns(1, 1);
    foreground.name = "programCut";
    foreground.instances[0].position.z = 3.0f;
    foreground.material.alphaMode = scene::AlphaMode::Mask;
    foreground.material.program = "cut";
    scene.procedurals.push_back(foreground);
    const auto masked = renderOnce(*context, scene, 0.0, 96, 96);
    CHECK(gpu::hashImage(unobstructed) == gpu::hashImage(masked));
    CHECK(coverage(masked).pixels > 40);

    // The guard: an opaque program (opacity 1) on the same column does occlude.
    scene.materialPrograms[0].ops[0].constant = glm::vec4(1.0f);
    const auto solid = renderOnce(*context, scene, 0.0, 96, 96);
    CHECK(gpu::hashImage(solid) != gpu::hashImage(unobstructed));
    CHECK(context->errorCount() == 0);
}

TEST_CASE("A masked procedural whose program writes no opacity is cut in depth by its texture alone (ADR-1590)",
          "[gpu][procedural][depth][adr1590]") {
    // The depth draws skip a program that cannot move the cutout. The texture's alpha must still cut the prepass
    // exactly as it does with no program, and an opaque texel must still occlude.
    auto context = makeContext();
    auto scene = columnScene(1);
    scene.camera.position = {0.0f, 1.0f, 8.0f};
    scene.camera.target = {0.0f, 1.0f, 0.0f};
    scene.procedurals[0].instances = gridInstances(1, 1, 1.0f);
    scene.procedurals[0].material.unlit = true;
    scene.procedurals[0].material.baseColor = {0.8f, 0.15f, 0.05f};
    const auto unobstructed = renderOnce(*context, scene, 0.0, 96, 96);

    scene::MaterialProgram tint; // writes the base colour only: no opacity register
    tint.name = "tint";
    scene::MaterialOp green;
    green.kind = scene::MaterialOpKind::Constant;
    green.dst = 0;
    green.constant = glm::vec4(0.1f, 0.9f, 0.2f, 1.0f);
    tint.ops = {green};
    tint.baseColorRegister = 0;
    REQUIRE_FALSE(tint.writesOpacity());
    scene.materialPrograms.push_back(tint);
    scene::TextureData texel;
    texel.name = "texel";
    texel.width = texel.height = 1;
    texel.data = {255, 255, 255, 0};
    auto foreground = columns(1, 1);
    foreground.name = "tinted";
    foreground.instances[0].position.z = 3.0f;
    foreground.material.alphaMode = scene::AlphaMode::Mask;
    foreground.material.program = "tint";
    foreground.material.baseColorTexture.texture = scene.addTexture(std::move(texel));
    scene.procedurals.push_back(foreground);
    const auto cut = renderOnce(*context, scene, 0.0, 96, 96);
    CHECK(gpu::hashImage(unobstructed) == gpu::hashImage(cut));
    CHECK(coverage(cut).pixels > 40);

    // The guard: the same texel opaque occludes, with and without the program, and the program colours it.
    scene.textures.back().data = {255, 255, 255, 255};
    const auto solid = renderOnce(*context, scene, 0.0, 96, 96);
    CHECK(gpu::hashImage(solid) != gpu::hashImage(unobstructed));
    scene.procedurals.back().material.program.clear();
    const auto plain = renderOnce(*context, scene, 0.0, 96, 96);
    CHECK(gpu::hashImage(plain) != gpu::hashImage(unobstructed));
    CHECK(gpu::hashImage(plain) != gpu::hashImage(solid));
    CHECK(context->errorCount() == 0);
}

TEST_CASE("Procedural instances render, coverage grows with count, frames are stable", "[gpu][procedural]") {
    auto ctx = makeContext();
    auto shaders = makeShaders(*ctx);
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    FrameTime time{};

    int previous = 0;
    for (const int count : {1, 8, 32, 128}) {
        INFO("instances " << count);
        const scene::Scene s = columnScene(count);
        auto img = renderer.renderToImage(s, time, 256, 256);
        REQUIRE(img.has_value());
        CHECK(ctx->errorCount() == 0);
        const Coverage c = coverage(*img);
        CHECK(c.pixels > previous);
        previous = c.pixels;
        const auto& st = renderer.stats();
        CHECK(st.procedural.objects == 1);
        CHECK(st.procedural.instances == static_cast<std::uint64_t>(count));
        CHECK(st.procedural.sourceMeshes == 1);
        CHECK(st.procedural.sourceTriangles > 0);
        CHECK(st.procedural.logicalTriangles == st.procedural.sourceTriangles * static_cast<std::uint64_t>(count));
        CHECK(st.procedural.instanceBufferBytes >= static_cast<std::uint64_t>(count) * sizeof(scene::InstanceRecord));
        CHECK(st.drawCalls >= 2); // procedural + tonemap
        CHECK(st.triangles >= st.procedural.logicalTriangles);

        auto again = renderer.renderToImage(s, time, 256, 256);
        REQUIRE(again.has_value());
        CHECK(gpu::hashImage(*img) == gpu::hashImage(*again));
        CHECK(renderer.stats().procedural.uploads == 0); // same structureVersion: nothing re-uploaded
        if (count == 128) {
            if (const char* dumpDir = std::getenv("AVGEN_DUMP_DIR")) {
                REQUIRE(gpu::writePpm(*img, std::filesystem::path(dumpDir) / "procedural_columns.ppm").has_value());
            }
        }
    }
    CHECK(previous > 500);

    // Invisible objects and empty instance lists draw nothing and raise no errors.
    scene::Scene hidden = columnScene(32);
    hidden.procedurals[0].visible = false;
    auto off = renderer.renderToImage(hidden, time, 64, 64);
    REQUIRE(off.has_value());
    CHECK(renderer.stats().procedural.objects == 0);
    CHECK(coverage(*off).pixels == 0);
    hidden.procedurals[0].visible = true;
    hidden.procedurals[0].instances.clear();
    auto empty = renderer.renderToImage(hidden, time, 64, 64);
    REQUIRE(empty.has_value());
    CHECK(renderer.stats().procedural.objects == 0);
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Twist deformer: amount 0 is the identity, amount 1 moves the silhouette", "[gpu][procedural]") {
    auto ctx = makeContext();
    const scene::Scene plain = columnScene(32);
    const auto base = renderOnce(*ctx, plain, 0.0);
    const std::uint64_t baseHash = gpu::hashImage(base);
    const Coverage baseCov = coverage(base);
    REQUIRE(baseCov.pixels > 0);

    // ADR-1591: an enabled deformer takes the finite-difference normal and a rigid draw the analytic one, the same
    // normal by two float paths, so amount 0 is the identity to rounding rather than to the bit: no pixel moves by
    // more than one level, and few move at all. (A disabled deformer, below, leaves the draw rigid: bit-identical.)
    scene::Scene zero = plain;
    zero.procedurals[0].deformers.push_back(twist(0.0f, scene::DeformSpace::World));
    const auto zeroImg = renderOnce(*ctx, zero, 0.0);
    {
        REQUIRE(zeroImg.rgba.size() == base.rgba.size());
        int worst = 0;
        std::size_t moved = 0;
        for (std::size_t i = 0; i < base.rgba.size(); ++i) {
            const int d = std::abs(static_cast<int>(zeroImg.rgba[i]) - static_cast<int>(base.rgba[i]));
            worst = std::max(worst, d);
            moved += d != 0 ? 1u : 0u;
        }
        CHECK(worst <= 1);
        CHECK(moved * 100 < base.rgba.size()); // under 1% of channels
    }

    scene::Scene twisted = plain;
    twisted.procedurals[0].deformers.push_back(twist(1.0f, scene::DeformSpace::World));
    const auto twistedImg = renderOnce(*ctx, twisted, 0.0);
    CHECK(gpu::hashImage(twistedImg) != baseHash);
    const Coverage tc = coverage(twistedImg);
    CHECK(tc.pixels > 0);
    const bool shifted = tc.minX != baseCov.minX || tc.maxX != baseCov.maxX || tc.minY != baseCov.minY || tc.maxY != baseCov.maxY;
    CHECK(shifted);

    // A disabled deformer is also the identity, and a local-space twist about the column axis
    // leaves a cylinder's silhouette alone but still renders (the geometry is rotationally symmetric).
    scene::Scene disabled = plain;
    disabled.procedurals[0].deformers.push_back(twist(3.0f, scene::DeformSpace::World));
    disabled.procedurals[0].deformers.back().enabled = false;
    CHECK(gpu::hashImage(renderOnce(*ctx, disabled, 0.0)) == baseHash);
    scene::Scene local = plain;
    local.procedurals[0].deformers.push_back(twist(2.0f, scene::DeformSpace::Local));
    const Coverage lc = coverage(renderOnce(*ctx, local, 0.0));
    CHECK(std::abs(lc.pixels - baseCov.pixels) < baseCov.pixels / 10);
    if (const char* dumpDir = std::getenv("AVGEN_DUMP_DIR")) {
        REQUIRE(gpu::writePpm(twistedImg, std::filesystem::path(dumpDir) / "procedural_twist.ppm").has_value());
    }
    CHECK(ctx->errorCount() == 0);
}

namespace {

// One lit sphere, seen from the front. A sphere twisted about its own axis is the same surface, so
// every twist of it has to render as the untwisted sphere does.
scene::Scene litSphereScene() {
    scene::Scene s;
    s.environment.backgroundColor = {0.0f, 0.0f, 0.0f};
    s.environment.showSkybox = false;
    s.camera.position = {0.0f, 0.0f, 6.0f};
    s.camera.target = {0.0f, 0.0f, 0.0f};
    scene::PunctualLight key;
    key.direction = glm::normalize(glm::vec3(-0.3f, -0.4f, -1.0f)); // from behind the camera
    key.intensity = 3.0f;
    s.addLight(key);

    scene::ProceduralGeometry g;
    g.name = "orb";
    g.source.kind = scene::PrimitiveKind::Sphere;
    g.source.radius = 1.5f;
    g.source.segments = 96;
    g.source.rings = 48;
    g.distribution.kind = scene::DistributionKind::Single;
    g.instances = gridInstances(1, 1, 1.0f);
    g.structureVersion = 1;
    g.meshHash = specHash(g.source) ^ 0x51u;
    g.material.baseColor = {0.8f, 0.8f, 0.8f};
    g.material.emissiveIntensity = 0.0f;
    g.material.roughness = 0.7f;
    s.procedurals.push_back(g);
    return s;
}

// Mean absolute difference per channel (0..255) over the pixels either image covers, and the share
// of the reference's lit pixels that the other renders at under half their brightness.
struct ImageDiff {
    double meanAbs = 0.0;
    double darkenedShare = 0.0;
};
ImageDiff diffImages(const gpu::Image8& ref, const gpu::Image8& img) {
    ImageDiff d;
    std::uint64_t covered = 0;
    std::uint64_t lit = 0;
    std::uint64_t darkened = 0;
    double sum = 0.0;
    for (std::uint32_t y = 0; y < ref.height; ++y) {
        for (std::uint32_t x = 0; x < ref.width; ++x) {
            const auto* a = ref.pixel(x, y);
            const auto* b = img.pixel(x, y);
            const int la = a[0] + a[1] + a[2];
            const int lb = b[0] + b[1] + b[2];
            if (la <= 15 && lb <= 15) {
                continue;
            }
            ++covered;
            for (int c = 0; c < 3; ++c) {
                sum += std::abs(static_cast<int>(a[c]) - static_cast<int>(b[c]));
            }
            if (la > 120) {
                ++lit;
                if (lb * 2 < la) {
                    ++darkened;
                }
            }
        }
    }
    d.meanAbs = covered > 0 ? sum / (3.0 * static_cast<double>(covered)) : 0.0;
    d.darkenedShare = lit > 0 ? static_cast<double>(darkened) / static_cast<double>(lit) : 0.0;
    return d;
}

} // namespace

// ADR-1021. The vertex stage rebuilds the normal by finite differences and used to flip it whenever
// it faced away from the *undeformed* normal. Any twist past a quarter turn -- which a twist with a
// speed always reaches -- turned the band of faces around its axis inside out: a sphere with twist
// speed 0.3 rendered a black equator from about five seconds on. The flip now comes from the
// handedness of the transform (a mirror), which is the only thing that can turn a surface over.
TEST_CASE("A twist past a quarter turn keeps its normals outward", "[gpu][procedural][adr1021]") {
    auto ctx = makeContext();
    const scene::Scene plain = litSphereScene();
    const auto base = renderOnce(*ctx, plain, 0.0);
    REQUIRE(coverage(base).pixels > 5000);

    struct Arm {
        const char* name;
        float amount;
        float speed;
        float phase;
        double time;
    };
    const Arm arms[] = {
        {"a half-turn phase (a rigid rotation)", 0.0f, 0.0f, 3.14159265f, 0.0},
        {"twist 4 rad/m across the sphere (+-344 degrees)", 4.0f, 0.0f, 0.0f, 0.0},
        {"twist speed 0.3 at 10 s (the art pass's case)", 0.0f, 0.3f, 0.0f, 10.0},
        {"a small twist (under a quarter turn)", 0.5f, 0.0f, 0.0f, 0.0},
    };
    int index = 0;
    for (const Arm& arm : arms) {
        INFO(arm.name);
        scene::Scene s = plain;
        scene::Deformer d = twist(arm.amount, scene::DeformSpace::Local);
        d.speed = arm.speed;
        d.phase = arm.phase;
        s.procedurals[0].deformers.push_back(d);
        const auto img = renderOnce(*ctx, s, arm.time);
        const ImageDiff diff = diffImages(base, img);
        INFO("mean abs diff " << diff.meanAbs << ", darkened share of lit pixels " << diff.darkenedShare);
        CHECK(diff.darkenedShare < 0.01);
        CHECK(diff.meanAbs < 3.0);
        if (const char* dumpDir = std::getenv("AVGEN_DUMP_DIR")) {
            const std::string file = "procedural_twist_normal_" + std::to_string(index) + ".ppm";
            REQUIRE(gpu::writePpm(img, std::filesystem::path(dumpDir) / file).has_value());
        }
        ++index;
    }
    CHECK(ctx->errorCount() == 0);
}

// The source transform is step 1 of the chain in procedural.hpp and the trailing factor of
// ProceduralGeometry::instanceMatrix(). It used to be honoured only on the CPU: the vertex shader
// ignored it, so an authored `sourceTransform` silently did nothing on screen.
TEST_CASE("Source transform places the source mesh before the deformers", "[gpu][procedural]") {
    auto ctx = makeContext();

    // One flat plate, seen from straight above, so its silhouette says which way it faces.
    scene::Scene s;
    s.environment.backgroundColor = {0.0f, 0.0f, 0.0f};
    s.environment.showSkybox = false;
    s.camera.position = {0.0f, 12.0f, 0.0f};
    s.camera.target = {0.0f, 0.0f, 0.0f};
    s.camera.up = {0.0f, 0.0f, -1.0f};
    scene::PunctualLight key;
    key.direction = glm::normalize(glm::vec3(-0.2f, -1.0f, -0.3f));
    key.intensity = 3.0f;
    s.addLight(key);

    scene::ProceduralGeometry g;
    g.name = "plate";
    g.source.kind = scene::PrimitiveKind::Box;
    g.source.size = {4.0f, 0.2f, 1.0f};
    g.source.subdivisions = 1;
    g.distribution.kind = scene::DistributionKind::Single; // matches the single record below
    g.instances = gridInstances(1, 1, 1.0f);
    g.structureVersion = 1;
    g.meshHash = specHash(g.source);
    g.material.baseColor = {0.85f, 0.7f, 0.55f};
    g.material.emissiveIntensity = 0.0f;
    s.procedurals.push_back(g);

    const auto flat = renderOnce(*ctx, s, 0.0);
    const Coverage flatCov = coverage(flat);
    REQUIRE(flatCov.pixels > 0);

    // An identity source transform changes nothing.
    scene::Scene identity = s;
    identity.procedurals[0].sourceTransform = scene::Transform{};
    ++identity.procedurals[0].structureVersion;
    CHECK(gpu::hashImage(renderOnce(*ctx, identity, 0.0)) == gpu::hashImage(flat));

    // A quarter turn about Y swaps the plate's long and short axes on screen.
    scene::Scene turned = s;
    turned.procedurals[0].sourceTransform.rotation =
        glm::angleAxis(glm::radians(90.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    ++turned.procedurals[0].structureVersion;
    const Coverage turnedCov = coverage(renderOnce(*ctx, turned, 0.0));
    REQUIRE(turnedCov.pixels > 0);
    const int flatWide = flatCov.maxX - flatCov.minX;
    const int flatTall = flatCov.maxY - flatCov.minY;
    const int turnedWide = turnedCov.maxX - turnedCov.minX;
    const int turnedTall = turnedCov.maxY - turnedCov.minY;
    CHECK(flatWide > flatTall);
    CHECK(turnedTall > turnedWide);

    // A translation moves the silhouette by the amount the CPU chain predicts.
    scene::Scene shifted = s;
    shifted.procedurals[0].sourceTransform.position = {3.0f, 0.0f, 0.0f};
    ++shifted.procedurals[0].structureVersion;
    const Coverage shiftedCov = coverage(renderOnce(*ctx, shifted, 0.0));
    REQUIRE(shiftedCov.pixels > 0);
    CHECK(shiftedCov.minX > flatCov.minX);
    CHECK(shiftedCov.maxX > flatCov.maxX);
    const glm::vec3 predicted = glm::vec3(shifted.procedurals[0].instanceMatrix(0) * glm::vec4(0, 0, 0, 1));
    CHECK(predicted.x > 2.9f);
    CHECK(predicted.x < 3.1f);

    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Procedural rendering is deterministic across renderers and animates with time", "[gpu][procedural]") {
    auto ctx = makeContext();
    scene::Scene s = columnScene(32);
    scene::Deformer sine;
    sine.kind = scene::DeformerKind::Sine;
    sine.space = scene::DeformSpace::World;
    sine.amount = 0.6f;
    sine.axis = {1.0f, 0.0f, 0.0f};
    sine.frequency = 1.5f;
    sine.speed = 2.0f;
    sine.displacementAxis = {0.0f, 1.0f, 0.0f};
    s.procedurals[0].deformers.push_back(sine);
    // Every deformer kind in one stack, so the whole shader path is exercised for errors too.
    scene::Deformer bend;
    bend.kind = scene::DeformerKind::Bend;
    bend.amount = 0.3f;
    bend.falloff = 1.0f;
    s.procedurals[0].deformers.push_back(bend);
    scene::Deformer noise;
    noise.kind = scene::DeformerKind::Noise;
    noise.amount = 0.05f;
    noise.scale = 2.0f;
    noise.speed = 0.5f;
    s.procedurals[0].deformers.push_back(noise);
    scene::Deformer disp;
    disp.kind = scene::DeformerKind::Displacement;
    disp.amount = 0.03f;
    disp.scale = 3.0f;
    s.procedurals[0].deformers.push_back(disp);

    const auto a = renderOnce(*ctx, s, 1.0);
    const auto b = renderOnce(*ctx, s, 1.0);
    CHECK(gpu::hashImage(a) == gpu::hashImage(b));
    const auto later = renderOnce(*ctx, s, 2.0);
    CHECK(gpu::hashImage(later) != gpu::hashImage(a));
    CHECK(coverage(a).pixels > 0);
    CHECK(coverage(later).pixels > 0);
    CHECK(ctx->errorCount() == 0);

    // A second context renders the same bytes.
    auto ctx2 = makeContext();
    const auto c = renderOnce(*ctx2, s, 1.0);
    CHECK(gpu::hashImage(c) == gpu::hashImage(a));
    CHECK(ctx2->errorCount() == 0);
}

namespace {
// A column field under a deformer stack that moves every vertex (sine, bend, noise), seen at a grazing angle so
// columns overlap: the depth test decides most of the frame.
scene::Scene deformedColumns() {
    scene::Scene s = columnScene(48);
    s.camera.position = {0.0f, 2.0f, 12.0f};
    scene::Deformer sine;
    sine.kind = scene::DeformerKind::Sine;
    sine.space = scene::DeformSpace::World;
    sine.amount = 0.6f;
    sine.axis = {1.0f, 0.0f, 0.0f};
    sine.frequency = 1.5f;
    sine.speed = 2.0f;
    sine.displacementAxis = {0.0f, 1.0f, 0.0f};
    s.procedurals[0].deformers.push_back(sine);
    scene::Deformer bend;
    bend.kind = scene::DeformerKind::Bend;
    bend.amount = 0.3f;
    bend.falloff = 1.0f;
    s.procedurals[0].deformers.push_back(bend);
    scene::Deformer noise;
    noise.kind = scene::DeformerKind::Noise;
    noise.amount = 0.05f;
    noise.scale = 2.0f;
    noise.speed = 0.5f;
    s.procedurals[0].deformers.push_back(noise);
    return s;
}
} // namespace

TEST_CASE("The depth-only procedural vertex stage lands on the lit pass's depth (ADR-1491)",
          "[gpu][procedural][depth][adr1491]") {
    // The prepass draws through vs_proc_depth (no normal, no velocity chain), the lit pass through vs_proc and tests
    // LessEqual against it. Were the two positions to differ by a bit, the lit pass would fail its test on the
    // surfaces it should draw and the frame would differ from the one rendered without a prepass.
    auto ctx = makeContext();
    scene::Scene s = deformedColumns();
    s.environment.depthPrepass = false;
    const auto without = renderOnce(*ctx, s, 1.0);
    s.environment.depthPrepass = true;
    const auto with = renderOnce(*ctx, s, 1.0);
    CHECK(coverage(with).pixels > 2000);
    CHECK(gpu::hashImage(with) == gpu::hashImage(without));
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Velocity on demand: the picture is unchanged and the chain is skipped only while unread (ADR-1492)",
          "[gpu][procedural][adr1492]") {
    auto ctx = makeContext();
    auto shaders = makeShaders(*ctx);
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    scene::Scene s = deformedColumns();
    FrameTime t{};
    t.renderTime = 1.0;
    CHECK_FALSE(renderer.velocityOnDemand()); // every renderer but the live editor's computes velocity
    auto always = renderer.renderToImage(s, t, 256, 256);
    REQUIRE(always.has_value());
    CHECK_FALSE(renderer.velocitySkipped());

    renderer.setVelocityOnDemand(true);
    auto onDemand = renderer.renderToImage(s, t, 256, 256);
    REQUIRE(onDemand.has_value());
    CHECK(renderer.velocitySkipped()); // no motion blur in this scene: nothing reads the target
    CHECK(gpu::hashImage(*onDemand) == gpu::hashImage(*always));

    // Motion blur open: the target is read, so it is written.
    s.post.motionBlurAmount = 1.0f;
    s.camera.lens.shutterAngle = 180.0f;
    auto blurred = renderer.renderToImage(s, t, 256, 256);
    REQUIRE(blurred.has_value());
    CHECK_FALSE(renderer.velocitySkipped());
    // ...unless the live level closes the motion-blur gate.
    rendering::QualitySettings q = renderer.qualitySettings();
    q.motionBlur = false;
    renderer.setQualitySettings(q);
    auto gated = renderer.renderToImage(s, t, 256, 256);
    REQUIRE(gated.has_value());
    CHECK(renderer.velocitySkipped());
    // An aux debug view reads it too.
    renderer.setAuxDebugView(rendering::AuxDebugView::Velocity);
    auto debug = renderer.renderToImage(s, t, 256, 256);
    REQUIRE(debug.has_value());
    CHECK_FALSE(renderer.velocitySkipped());
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Velocity on demand changes neither seek nor play, and motion blur switched on mid-run is right on its "
          "first frame "
          "(ADR-1492)",
          "[gpu][procedural][adr1492]") {
    // The previous-frame chain is a pure function of last frame's time and matrices, never a stored history, so a
    // frame that computes it after frames that skipped it must match a renderer that never skipped.
    auto ctx = makeContext();
    auto shaders = makeShaders(*ctx);
    const auto frameAt = [](int i) {
        FrameTime t{};
        t.renderTime = 1.0 + i / 30.0;
        t.deltaTime = i == 0 ? 0.0 : 1.0 / 30.0;
        t.frameIndex = static_cast<std::uint64_t>(i);
        return t;
    };
    scene::Scene still = deformedColumns();
    scene::Scene blur = still;
    blur.post.motionBlurAmount = 1.0f;
    blur.camera.lens.shutterAngle = 180.0f;
    constexpr int kSwitch = 4;

    // Play, on demand: frames 0..3 without motion blur (the chain skipped), then frame 4 with it.
    rendering::SceneRenderer onDemand(*ctx, shaders);
    REQUIRE(onDemand.init().has_value());
    onDemand.setVelocityOnDemand(true);
    std::uint64_t playStill = 0;
    for (int i = 0; i < kSwitch; ++i) {
        auto img = onDemand.renderToImage(still, frameAt(i), 256, 256);
        REQUIRE(img.has_value());
        CHECK(onDemand.velocitySkipped());
        playStill = gpu::hashImage(*img);
    }
    auto switched = onDemand.renderToImage(blur, frameAt(kSwitch), 256, 256);
    REQUIRE(switched.has_value());
    CHECK_FALSE(onDemand.velocitySkipped());

    // The reference: the same frames from a renderer that always writes velocity.
    rendering::SceneRenderer always(*ctx, shaders);
    REQUIRE(always.init().has_value());
    std::uint64_t referenceStill = 0;
    for (int i = 0; i < kSwitch; ++i) {
        auto img = always.renderToImage(still, frameAt(i), 256, 256);
        REQUIRE(img.has_value());
        referenceStill = gpu::hashImage(*img);
    }
    auto reference = always.renderToImage(blur, frameAt(kSwitch), 256, 256);
    REQUIRE(reference.has_value());
    CHECK(playStill == referenceStill);
    CHECK(gpu::hashImage(*switched) == gpu::hashImage(*reference));
    // And the blur is really there: a sharp frame at the same instant differs.
    auto sharp = always.renderToImage(still, frameAt(kSwitch), 256, 256);
    REQUIRE(sharp.has_value());
    CHECK(gpu::hashImage(*sharp) != gpu::hashImage(*reference));

    // A seek (a fresh renderer opening at frame 3) draws the same with and without on-demand velocity. Seek and play
    // can differ by the renderer's own frame-to-frame state; on-demand velocity adds nothing to that.
    rendering::SceneRenderer seek(*ctx, shaders);
    REQUIRE(seek.init().has_value());
    seek.setVelocityOnDemand(true);
    auto sought = seek.renderToImage(still, frameAt(kSwitch - 1), 256, 256);
    REQUIRE(sought.has_value());
    CHECK(seek.velocitySkipped());
    rendering::SceneRenderer seekAlways(*ctx, shaders);
    REQUIRE(seekAlways.init().has_value());
    auto soughtAlways = seekAlways.renderToImage(still, frameAt(kSwitch - 1), 256, 256);
    REQUIRE(soughtAlways.has_value());
    CHECK(gpu::hashImage(*sought) == gpu::hashImage(*soughtAlways));
    // ...and with motion blur open, a seek straight onto the switch frame matches the never-skipping renderer's.
    rendering::SceneRenderer seekBlur(*ctx, shaders);
    REQUIRE(seekBlur.init().has_value());
    seekBlur.setVelocityOnDemand(true);
    auto soughtBlur = seekBlur.renderToImage(blur, frameAt(kSwitch), 256, 256);
    REQUIRE(soughtBlur.has_value());
    rendering::SceneRenderer seekBlurAlways(*ctx, shaders);
    REQUIRE(seekBlurAlways.init().has_value());
    auto soughtBlurAlways = seekBlurAlways.renderToImage(blur, frameAt(kSwitch), 256, 256);
    REQUIRE(soughtBlurAlways.has_value());
    CHECK(gpu::hashImage(*soughtBlur) == gpu::hashImage(*soughtBlurAlways));
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("4096 procedural instances render without GPU errors and re-upload only on structural change",
          "[gpu][procedural]") {
    auto ctx = makeContext();
    auto shaders = makeShaders(*ctx);
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    scene::Scene s;
    s.environment.backgroundColor = {0.0f, 0.0f, 0.0f};
    s.camera.position = {0.0f, 12.0f, 26.0f};
    s.camera.target = {0.0f, 0.0f, 0.0f};
    s.addLight(scene::PunctualLight{});
    s.procedurals.push_back(columns(4096, 64, 0.5f));
    s.procedurals[0].deformers.push_back(twist(0.2f, scene::DeformSpace::World));
    FrameTime time{};
    auto img = renderer.renderToImage(s, time, 256, 256);
    REQUIRE(img.has_value());
    CHECK(ctx->errorCount() == 0);
    CHECK(renderer.stats().procedural.instances == 4096);
    CHECK(renderer.stats().procedural.uploads == 1);
    CHECK(renderer.stats().procedural.deformers == 1);
    CHECK(coverage(*img).pixels > 1000);

    // Same structure, new frame: no upload. Bumped structureVersion: one upload. More instances
    // than the buffer holds: the buffer grows and uploads once.
    (void)renderer.renderToImage(s, time, 64, 64);
    CHECK(renderer.stats().procedural.uploads == 0);
    s.procedurals[0].structureVersion = 2;
    (void)renderer.renderToImage(s, time, 64, 64);
    CHECK(renderer.stats().procedural.uploads == 1);
    s.procedurals[0].instances = gridInstances(5000, 64, 0.5f);
    s.procedurals[0].structureVersion = 3;
    (void)renderer.renderToImage(s, time, 64, 64);
    CHECK(renderer.stats().procedural.uploads == 1);
    CHECK(renderer.stats().procedural.instances == 5000);
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Distance fog pulls a far object towards the fog colour", "[gpu][procedural][fog]") {
    auto ctx = makeContext();
    scene::Scene s;
    const glm::vec3 fog{0.6f, 0.6f, 0.6f};
    s.environment.backgroundColor = fog; // fully fogged surfaces converge on the background
    s.environment.fogColor = fog;
    s.environment.showSkybox = false;
    s.camera.position = {0.0f, 0.0f, 0.0f};
    s.camera.target = {0.0f, 0.0f, -1.0f};
    s.camera.farPlane = 500.0f;
    scene::MeshData cube;
    {
        // A box source mesh via the procedural generator keeps this test free of other helpers.
        scene::SourceSpec spec;
        spec.kind = scene::PrimitiveKind::Box;
        spec.size = {6.0f, 6.0f, 6.0f};
        auto made = scene::makeSourceMesh(spec);
        REQUIRE(made.has_value());
        cube = std::move(*made);
    }
    const auto mesh = s.addMesh(std::move(cube));
    auto& e = s.addEntity("far-cube", mesh);
    e.transform.position = {0.0f, 0.0f, -40.0f};
    e.material.baseColor = {0.05f, 0.05f, 0.05f};
    e.material.emissiveIntensity = 0.0f;
    e.material.roughness = 1.0f;
    s.addLight(scene::PunctualLight{});

    auto dist = [](const gpu::Image8& img) {
        const auto* centre = img.pixel(img.width / 2, img.height / 2);
        const auto* corner = img.pixel(1, 1);
        return std::abs(int(centre[0]) - int(corner[0])) + std::abs(int(centre[1]) - int(corner[1])) +
               std::abs(int(centre[2]) - int(corner[2]));
    };
    // ADR-705: the surface fog is the air's one density under Beer--Lambert, and `volumeMaxDistance`
    // 0 keeps the march off so this is the surface pass alone. Was exp-squared `fogDensity` 0.05,
    // exp(-(40 * 0.05)^2) = exp(-4); the same exp(-4) is now 0.2 * absorption 0.5 * 40 m.
    s.environment.volumeMaxDistance = 0.0f;
    s.environment.volumeDensity = 0.0f;
    const auto clear = renderOnce(*ctx, s, 0.0, 64, 64);
    s.environment.volumeDensity = 0.2f; // distance 40 -> exp(-4): almost fully fogged
    const auto foggy = renderOnce(*ctx, s, 0.0, 64, 64);
    const int clearDist = dist(clear);
    const int foggyDist = dist(foggy);
    INFO("clear " << clearDist << " foggy " << foggyDist);
    CHECK(clearDist > 100);      // a dark cube against a grey background
    CHECK(foggyDist < clearDist / 4);
    CHECK(gpu::hashImage(clear) != gpu::hashImage(foggy));
    // Density 0 with a different fog colour is a no-op.
    s.environment.volumeDensity = 0.0f;
    s.environment.fogColor = {1.0f, 0.0f, 0.0f};
    CHECK(gpu::hashImage(renderOnce(*ctx, s, 0.0, 64, 64)) == gpu::hashImage(clear));
    CHECK(ctx->errorCount() == 0);
}

// Hidden performance probe: `avgen_render_tests "[.perf][procedural]"` (Release). Reports GPU
// and CPU-update time per frame for 1,000 and 10,000 instances of a 24-segment cylinder at
// 1280x720 with no deformation, one deformer, three deformers, and a noise deformer.
TEST_CASE("Procedural instancing throughput", "[.perf][procedural]") {
    auto ctx = makeContext();
    auto shaders = makeShaders(*ctx);
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());

    struct Config {
        const char* name;
        std::vector<scene::Deformer> stack;
    };
    scene::Deformer bend;
    bend.kind = scene::DeformerKind::Bend;
    bend.amount = 0.2f;
    scene::Deformer sine;
    sine.kind = scene::DeformerKind::Sine;
    sine.space = scene::DeformSpace::World;
    sine.amount = 0.3f;
    sine.speed = 1.0f;
    scene::Deformer noise;
    noise.kind = scene::DeformerKind::Noise;
    noise.amount = 0.1f;
    noise.scale = 1.5f;
    noise.speed = 0.5f;
    const std::vector<Config> configs = {
        {"none", {}},
        {"one (twist)", {twist(0.5f, scene::DeformSpace::Local)}},
        {"three (twist, bend, sine)", {twist(0.5f, scene::DeformSpace::Local), bend, sine}},
        {"noise", {noise}},
    };
    for (const int count : {1000, 10000}) {
        for (const auto& cfg : configs) {
            scene::Scene s;
            s.camera.position = {0.0f, 20.0f, 60.0f};
            s.camera.target = {0.0f, 0.0f, 0.0f};
            s.addLight(scene::PunctualLight{});
            s.procedurals.push_back(columns(count, 100, 0.7f));
            s.procedurals[0].source.radialSegments = 24;
            s.procedurals[0].source.heightSegments = 4;
            s.procedurals[0].meshHash = specHash(s.procedurals[0].source);
            s.procedurals[0].deformers = cfg.stack;
            FixedStepClock clock(60.0);
            double gpuSum = 0.0, cpuSum = 0.0;
            int counted = 0;
            for (int i = 0; i < 90; ++i) {
                auto img = renderer.renderToImage(s, clock.tick(), 1280, 720);
                REQUIRE(img.has_value());
                if (i >= 30 && renderer.stats().gpuFrameMs >= 0.0) {
                    gpuSum += renderer.stats().gpuFrameMs;
                    cpuSum += renderer.stats().procedural.cpuUpdateMs;
                    ++counted;
                }
            }
            CHECK(ctx->errorCount() == 0);
            WARN("procedural " << count << " instances, " << cfg.name << ": GPU " << (counted ? gpuSum / counted : -1.0)
                               << " ms/frame, CPU update " << (counted ? cpuSum / counted : -1.0) << " ms, "
                               << renderer.stats().procedural.logicalTriangles << " triangles");
        }
    }
}

// ADR-1672: the Hinge deformer on the GPU -- amount 0 is the identity, an angle turns the masked part; and the world
// flag's move from 8 to 16 leaves a world-space deformer drawing what it drew (the Twist case above covers it).
TEST_CASE("Hinge deformer: amount 0 is the identity, an angle moves the masked part", "[gpu][procedural][adr1672]") {
    auto ctx = makeContext();
    const scene::Scene plain = columnScene(1);
    const auto base = renderOnce(*ctx, plain, 0.0);
    const Coverage baseCov = coverage(base);
    REQUIRE(baseCov.pixels > 0);
    scene::Deformer h;
    h.kind = scene::DeformerKind::Hinge;
    h.space = scene::DeformSpace::Local;
    h.axis = {1.0f, 0.0f, 0.0f};
    h.displacementAxis = {0.0f, 0.0f, 1.0f};
    h.center = {0.0f, 0.0f, 0.0f};
    h.phase = 0.0f;
    h.falloff = 4.0f;
    h.frequency = 4.0f;
    h.speed = 0.0f;
    h.scale = -1.0f;
    h.amount = 0.0f;
    scene::Scene zero = plain;
    zero.procedurals[0].deformers.push_back(h);
    const auto zeroImg = renderOnce(*ctx, zero, 0.0);
    REQUIRE(zeroImg.rgba.size() == base.rgba.size());
    int worst = 0;
    for (std::size_t i = 0; i < base.rgba.size(); ++i) {
        worst = std::max(worst, std::abs(static_cast<int>(zeroImg.rgba[i]) - static_cast<int>(base.rgba[i])));
    }
    CHECK(worst <= 1); // ADR-1591: the finite-difference normal against the analytic one, to rounding
    scene::Scene turned = plain;
    h.amount = 0.6f;
    turned.procedurals[0].deformers.push_back(h);
    const auto turnedImg = renderOnce(*ctx, turned, 0.0);
    CHECK(gpu::hashImage(turnedImg) != gpu::hashImage(base));
    const Coverage tc = coverage(turnedImg);
    CHECK(tc.pixels > 0);
    CHECK((tc.minX != baseCov.minX || tc.maxX != baseCov.maxX || tc.minY != baseCov.minY || tc.maxY != baseCov.maxY));
    // the purse (tension, packed as the forward vector's length past 1) reaches the shader and moves the surface
    scene::Scene pursed = plain;
    h.tension = 1.5f;
    pursed.procedurals[0].deformers.push_back(h);
    const auto pursedImg = renderOnce(*ctx, pursed, 0.0);
    CHECK(gpu::hashImage(pursedImg) != gpu::hashImage(turnedImg));
    CHECK(ctx->errorCount() == 0);
}

namespace {

// ADR-1673: one render through a fresh renderer with the unlit fast path on or off, and that frame's count of draws
// it took.
struct FastPathFrame {
    gpu::Image8 image;
    std::uint32_t fastDraws = 0;
};

FastPathFrame renderFastPath(gpu::Context& ctx, const scene::Scene& s, bool fast) {
    auto shaders = makeShaders(ctx);
    rendering::SceneRenderer renderer(ctx, shaders);
    REQUIRE(renderer.init().has_value());
    renderer.procedurals().setUnlitFastPath(fast);
    FrameTime t{};
    t.renderTime = 0.5;
    auto img = renderer.renderToImage(s, t, 192, 192);
    REQUIRE(img.has_value());
    return {*img, renderer.stats().procedural.unlitFastDraws};
}

int worstChannelDifference(const gpu::Image8& a, const gpu::Image8& b) {
    REQUIRE(a.rgba.size() == b.rgba.size());
    int worst = 0;
    for (std::size_t i = 0; i < a.rgba.size(); ++i) {
        worst = std::max(worst, std::abs(static_cast<int>(a.rgba[i]) - static_cast<int>(b.rgba[i])));
    }
    return worst;
}

// An unlit column scene whose surfaces glow with a program of the eligible kind: a world-space gradient through an
// OKLab ramp, quantised -- what the Talking Heads background is made of.
scene::Scene unlitProgramScene(bool unlit, scene::MaterialInput extraInput = scene::MaterialInput::WorldPosition) {
    scene::Scene s = columnScene(6);
    scene::MaterialProgram p;
    p.name = "glow";
    const auto op = [](scene::MaterialOpKind kind, int dst, int a = 0) {
        scene::MaterialOp o;
        o.kind = kind;
        o.dst = dst;
        o.srcA = a;
        return o;
    };
    scene::MaterialOp world = op(scene::MaterialOpKind::Input, 0);
    world.input = scene::MaterialInput::WorldPosition;
    scene::MaterialOp grad = op(scene::MaterialOpKind::Gradient, 1, 0);
    grad.value = 0.15f;
    grad.constant = {0.6f, 0.8f, 0.0f, 0.5f};
    scene::MaterialOp ramp = op(scene::MaterialOpKind::OklabRamp, 2, 1);
    ramp.constant = {0.1f, 0.05f, 0.4f, 1.0f};
    ramp.constant2 = {0.5f, 0.1f, 0.8f, 1.0f};
    ramp.constant3 = {0.9f, 0.2f, 0.6f, 1.0f};
    ramp.constant4 = {0.2f, 0.4f, 1.0f, 1.0f};
    scene::MaterialOp extra = op(scene::MaterialOpKind::Input, 3);
    extra.input = extraInput;
    p.ops = {world, grad, ramp, extra};
    p.emissionRegister = 2;
    s.materialPrograms.push_back(p);
    s.procedurals[0].material.program = "glow";
    s.procedurals[0].material.unlit = unlit;
    return s;
}

} // namespace

TEST_CASE("Unlit fast path: an eligible unlit surface draws through it and looks the same (ADR-1673)",
          "[gpu][procedural][adr1673]") {
    auto ctx = makeContext();
    const scene::Scene s = unlitProgramScene(true);
    const FastPathFrame fast = renderFastPath(*ctx, s, true);
    const FastPathFrame full = renderFastPath(*ctx, s, false);
    CHECK(fast.fastDraws > 0);   // the fast path is actually taken ...
    CHECK(full.fastDraws == 0);  // ... and off means off
    REQUIRE(coverage(fast.image).pixels > 0);
    // the same colour: the same program, emission lane, waves and fog, minus the lighting it never used
    CHECK(worstChannelDifference(fast.image, full.image) <= 1);
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Unlit fast path: a lit surface, and an unlit one whose program needs the full path, never take it "
          "(ADR-1673)", "[gpu][procedural][adr1673]") {
    auto ctx = makeContext();
    SECTION("lit: on and off are the same image, bit for bit") {
        const scene::Scene s = unlitProgramScene(false);
        const FastPathFrame on = renderFastPath(*ctx, s, true);
        const FastPathFrame off = renderFastPath(*ctx, s, false);
        CHECK(on.fastDraws == 0);
        CHECK(gpu::hashImage(on.image) == gpu::hashImage(off.image));
    }
    SECTION("unlit, but the program reads ambient occlusion: the full path, the same image") {
        const scene::Scene s = unlitProgramScene(true, scene::MaterialInput::Occlusion);
        const FastPathFrame on = renderFastPath(*ctx, s, true);
        const FastPathFrame off = renderFastPath(*ctx, s, false);
        CHECK(on.fastDraws == 0);
        CHECK(gpu::hashImage(on.image) == gpu::hashImage(off.image));
    }
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Blocks deformer: amount 0 is the identity, a share of displaced cells moves the surface (ADR-1674)",
          "[gpu][procedural][adr1674]") {
    auto ctx = makeContext();
    const scene::Scene plain = columnScene(1);
    const auto base = renderOnce(*ctx, plain, 0.0);
    scene::Deformer b;
    b.kind = scene::DeformerKind::Blocks;
    b.space = scene::DeformSpace::World;
    b.frequency = 2.0f;
    b.scale = 1.0f;
    b.falloff = 1.0f;
    b.displacementAxis = {1.0f, 0.0f, 0.0f};
    b.amount = 0.0f;
    scene::Scene zero = plain;
    zero.procedurals[0].deformers.push_back(b);
    const auto zeroImg = renderOnce(*ctx, zero, 0.0);
    int worst = 0;
    for (std::size_t i = 0; i < base.rgba.size(); ++i) {
        worst = std::max(worst, std::abs(static_cast<int>(zeroImg.rgba[i]) - static_cast<int>(base.rgba[i])));
    }
    CHECK(worst <= 1);
    scene::Scene moved = plain;
    b.amount = 0.6f;
    moved.procedurals[0].deformers.push_back(b);
    CHECK(gpu::hashImage(renderOnce(*ctx, moved, 0.0)) != gpu::hashImage(base));
    CHECK(ctx->errorCount() == 0);
}

namespace {

// ADR-2237: one render with the plain-mesh vertex variant on or off, and how many draws took it.
struct PlainFrame {
    gpu::Image8 image;
    std::uint32_t plainDraws = 0;
};

PlainFrame renderPlain(rendering::SceneRenderer& renderer, const scene::Scene& s, bool plain) {
    renderer.procedurals().setPlainVertexPath(plain);
    FrameTime t{};
    t.renderTime = 0.75;
    auto img = renderer.renderToImage(s, t, 192, 192);
    REQUIRE(img.has_value());
    return {*img, renderer.stats().procedural.plainDraws};
}

PlainFrame renderPlainFresh(gpu::Context& ctx, const scene::Scene& s, bool plain) {
    auto shaders = makeShaders(ctx);
    rendering::SceneRenderer renderer(ctx, shaders);
    REQUIRE(renderer.init().has_value());
    return renderPlain(renderer, s, plain);
}

// The column field with its instances turned, scaled and (for `mirror`) turned inside out, so the plain chain's
// instance transform is exercised on every axis it has.
scene::Scene plainCaseScene(const std::string& which) {
    scene::Scene s = columnScene(24);
    auto& inst = s.procedurals[0].instances;
    for (std::size_t i = 0; i < inst.size(); ++i) {
        const float a = 0.37f * static_cast<float>(i);
        if (which == "rotated" || which == "scaled" || which == "mirrored") {
            const glm::quat q = glm::angleAxis(a, glm::normalize(glm::vec3(0.3f, 1.0f, 0.2f)));
            inst[i].rotation = {q.x, q.y, q.z, q.w};
        }
        if (which == "scaled") {
            inst[i].scale = {0.6f + 0.05f * static_cast<float>(i % 7), 1.4f, 0.8f, inst[i].scale.w};
        }
        if (which == "mirrored") {
            inst[i].scale = {-1.0f, 1.0f, i % 2 == 0 ? 1.0f : -1.0f, inst[i].scale.w};
        }
    }
    if (which == "object-transform") { // the object matrix (the arrangement's transform) and the source transform
        s.procedurals[0].distributionTransform.position = {0.4f, 0.2f, -0.3f};
        s.procedurals[0].distributionTransform.rotation = glm::angleAxis(0.4f, glm::vec3(0.0f, 1.0f, 0.0f));
        s.procedurals[0].distributionTransform.scale = {1.2f, 0.9f, 1.1f};
        s.procedurals[0].sourceTransform.scale = {1.0f, 0.7f, 1.0f};
    }
    if (which == "disabled-deformer") { // a stack whose every slot is disabled draws plain
        auto d = twist(2.0f, scene::DeformSpace::Local);
        d.enabled = false;
        s.procedurals[0].deformers.push_back(d);
    }
    return s;
}

} // namespace

TEST_CASE("Plain-mesh vertex variant: a procedural with no enabled deformer draws through it, bit-identical "
          "(ADR-2237)",
          "[gpu][procedural][adr2237]") {
    auto ctx = makeContext();
    for (const std::string which : {"identity", "rotated", "scaled", "mirrored", "object-transform", "disabled-deformer"}) {
        INFO(which);
        const scene::Scene s = plainCaseScene(which);
        const PlainFrame plain = renderPlainFresh(*ctx, s, true);
        const PlainFrame general = renderPlainFresh(*ctx, s, false);
        CHECK(plain.plainDraws > 0);    // the variant is actually taken ...
        CHECK(general.plainDraws == 0); // ... and the comparison arm does not take it
        CHECK(coverage(plain.image).pixels > 500);
        CHECK(gpu::hashImage(plain.image) == gpu::hashImage(general.image));
    }
    // the unlit fast path's plain pair
    const scene::Scene unlit = unlitProgramScene(true);
    const PlainFrame plain = renderPlainFresh(*ctx, unlit, true);
    const PlainFrame general = renderPlainFresh(*ctx, unlit, false);
    CHECK(plain.plainDraws > 0);
    CHECK(gpu::hashImage(plain.image) == gpu::hashImage(general.image));
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Plain-mesh vertex variant: enabling a deformer mid-run takes the general path, disabling it returns, "
          "and no pipeline is built on a frame (ADR-2237)",
          "[gpu][procedural][adr2237]") {
    auto ctx = makeContext();
    scene::Scene s = plainCaseScene("rotated");
    s.procedurals[0].deformers.push_back(twist(2.0f, scene::DeformSpace::Local));
    s.procedurals[0].deformers[0].enabled = false;
    scene::Scene twisted = s;
    twisted.procedurals[0].deformers[0].enabled = true;
    const PlainFrame twistedReference = renderPlainFresh(*ctx, twisted, false); // the general path, fresh

    auto shaders = makeShaders(*ctx);
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    const PlainFrame first = renderPlain(renderer, s, true);
    CHECK(first.plainDraws > 0);
    const gpu::PipelineCounters before = gpu::pipelineCounters();
    const std::uint64_t startedBefore = gpu::pipelineCompileProgress().started;

    s.procedurals[0].deformers[0].enabled = true; // the toggle, on the same renderer
    const PlainFrame on = renderPlain(renderer, s, true);
    CHECK(on.plainDraws == 0);
    CHECK(gpu::hashImage(on.image) == gpu::hashImage(twistedReference.image)); // the deformer's pixels
    CHECK(gpu::hashImage(on.image) != gpu::hashImage(first.image));

    s.procedurals[0].deformers[0].enabled = false;
    const PlainFrame off = renderPlain(renderer, s, true);
    CHECK(off.plainDraws > 0);
    CHECK(gpu::hashImage(off.image) == gpu::hashImage(first.image));

    const gpu::PipelineCounters after = gpu::pipelineCounters();
    CHECK(after.renderPipelines == before.renderPipelines);
    CHECK(after.shaderModules == before.shaderModules);
    CHECK(gpu::pipelineCompileProgress().started == startedBefore);
    CHECK(ctx->errorCount() == 0);
}
