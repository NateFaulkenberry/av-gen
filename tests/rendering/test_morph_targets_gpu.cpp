// Morph targets on the GPU. A sheet (a flag) with two blend shapes, imported from a GLB the way Blender writes shape
// keys, drawn by the skinned path with its weights:
//
//   - the morph moves the right pixels: the free edge, not the pole;
//   - a morphed sheet draws, shades, casts and fills the depth exactly as the same shape baked into a plain mesh does
//     (so the lit pass, the depth prepass and the shadow pass all morph, and agree);
//   - skin and morph compose: the shape turned by its joint is the shape turned by its node;
//   - motion vectors: a morphing sheet writes them, a held one does not;
//   - at zero weights the draw is the bits of the same sheet with no morph data at all;
//   - a cold renderer draws the bits a warm one does.
// And, hidden, the GPU cost at 1080p of a 10k-vertex sheet with eight targets blending.
#include "assets/gltf_loader.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "gpu/context.hpp"
#include "gpu/frame_timeline.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene.hpp"
#include "support/morph_fixture.hpp"

#include <catch2/catch_test_macros.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <span>
#include <unistd.h>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;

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

constexpr std::uint32_t kW = 192;
constexpr std::uint32_t kH = 128;

fs::path tempDir() {
    const fs::path dir = fs::temp_directory_path() / ("avgen_morph_gpu_" + std::to_string(::getpid()));
    fs::create_directories(dir);
    return dir;
}

FrameTime frameAt(std::uint64_t index) {
    FrameTime t;
    t.frameIndex = index;
    t.renderTime = static_cast<double>(index) / 60.0;
    t.deltaTime = 1.0 / 60.0;
    return t;
}

// The sheet in a lit stage: a floor under it, a key light casting shadows, the camera in front and above. The sheet
// stands at x 0..2, y 1..2 (z = 0), facing the camera; Billow pushes its free edge towards +z, so it swings out over
// the floor and its shadow moves.
scene::Scene stage(const testsupport::MorphSheet& sheet, const std::string& name) {
    scene::Scene s;
    const fs::path file = testsupport::writeMorphGlb(tempDir() / (name + ".glb"), sheet);
    REQUIRE(assets::loadGltf(file, s).has_value());
    for (scene::Entity& e : s.entities) {
        e.transform.position += glm::vec3(0.0f, 1.0f, 0.0f);
        e.material.baseColor = glm::vec3(0.8f, 0.3f, 0.2f);
        e.material.roughness = 0.7f;
        e.material.doubleSided = true;
        e.castsShadow = true;
    }
    scene::MeshData floor;
    floor.vertices = {{{-4, 0, -3}, {0, 1, 0}, {0, 0}}, {{6, 0, -3}, {0, 1, 0}, {1, 0}},
                      {{6, 0, 4}, {0, 1, 0}, {1, 1}}, {{-4, 0, 4}, {0, 1, 0}, {0, 1}}};
    floor.indices = {0, 2, 1, 0, 3, 2};
    scene::Entity& f = s.addEntity("floor", s.addMesh(std::move(floor)));
    f.material.baseColor = glm::vec3(0.7f);
    f.material.roughness = 0.9f;
    s.environment.backgroundColor = glm::vec3(0.0f);
    s.environment.showSkybox = false;
    s.environment.environmentIntensity = 0.0f;
    s.camera.position = {1.0f, 4.0f, 6.0f};
    s.camera.target = {1.0f, 0.8f, 0.5f};
    s.camera.fovYRadians = 0.8f;
    s.camera.nearPlane = 0.3f;
    s.camera.farPlane = 60.0f;
    scene::PunctualLight key;
    key.name = "key";
    key.type = scene::PunctualLight::Type::Directional;
    key.direction = glm::normalize(glm::vec3(-0.2f, -1.0f, -0.6f));
    key.intensity = 4.0f;
    key.castsShadow = true;
    key.contactShadow = false;
    key.softness = 0.05f;
    s.addLight(key);
    scene::PunctualLight fill;
    fill.name = "fill";
    fill.type = scene::PunctualLight::Type::Directional;
    fill.direction = glm::normalize(glm::vec3(0.0f, -0.3f, -1.0f));
    fill.intensity = 2.0f;
    s.addLight(fill);
    return s;
}

scene::Entity& sheetOf(scene::Scene& s) {
    for (scene::Entity& e : s.entities) {
        if (e.name == "sheet") {
            return e;
        }
    }
    FAIL("no sheet");
    return s.entities.front();
}

// Sets the sheet's rig's weights, this frame's and last frame's, as a posed rig would hold them.
void setWeights(scene::Scene& s, std::vector<float> now, std::vector<float> before) {
    scene::SkinnedRig& rig = s.rigs.at(sheetOf(s).rig);
    rig.pose.weights = std::move(now);
    rig.previousWeights = std::move(before);
    ++rig.paletteVersion;
}

// The same sheet with its shape at `weights` baked into plain vertices: no morph data, no rig.
scene::Scene baked(const testsupport::MorphSheet& sheet, const std::vector<float>& weights, const std::string& name) {
    scene::Scene s = stage(sheet, name);
    scene::Entity& e = sheetOf(s);
    scene::MeshData& mesh = s.meshes.at(e.mesh);
    std::array<scene::ActiveMorph, scene::kMaxActiveMorphTargets> active{};
    const std::uint32_t n = scene::activeMorphTargets(weights, active);
    for (std::size_t v = 0; v < mesh.vertices.size(); ++v) {
        scene::morphVertex(mesh, std::span<const scene::ActiveMorph>(active.data(), n), v, mesh.vertices[v].position,
                           mesh.vertices[v].normal);
    }
    mesh.morph = {};
    mesh.skin.clear();
    e.rig = scene::kInvalidRig;
    e.morphFirst = scene::Entity::kNoMorph;
    s.rigs.clear();
    return s;
}

gpu::Image8 render(rendering::SceneRenderer& renderer, const scene::Scene& s, std::uint64_t frame = 1) {
    renderer.resetTemporalHistory();
    auto image = renderer.renderToImage(s, frameAt(frame), kW, kH);
    REQUIRE(image.has_value());
    return std::move(*image);
}

// Pixels whose luminance differs by more than `tolerance` levels, in a region.
int differing(const gpu::Image8& a, const gpu::Image8& b, int tolerance, std::uint32_t x0 = 0, std::uint32_t x1 = kW,
              std::uint32_t y0 = 0, std::uint32_t y1 = kH) {
    int n = 0;
    for (std::uint32_t y = y0; y < y1; ++y) {
        for (std::uint32_t x = x0; x < x1; ++x) {
            const std::uint8_t* p = a.pixel(x, y);
            const std::uint8_t* q = b.pixel(x, y);
            for (int c = 0; c < 3; ++c) {
                if (std::abs(static_cast<int>(p[c]) - static_cast<int>(q[c])) > tolerance) {
                    ++n;
                    break;
                }
            }
        }
    }
    return n;
}

} // namespace

TEST_CASE("Morph targets on the GPU: the shape moves the right pixels, and every pass morphs alike",
          "[gpu][morph]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    const testsupport::MorphSheet sheet;

    scene::Scene rest = stage(sheet, "rest");
    setWeights(rest, {0.0f, 0.0f}, {0.0f, 0.0f});
    scene::Scene billow = stage(sheet, "billow");
    setWeights(billow, {0.0f, 1.0f}, {0.0f, 1.0f});
    const gpu::Image8 atRest = render(renderer, rest);
    const gpu::Image8 billowed = render(renderer, billow);

    // The pole edge (x = 0, the left of the frame) does not move; the free edge (x = 2) swings towards the camera.
    // Columns are measured from where the sheet's ends project.
    const int changed = differing(atRest, billowed, 8);
    const int poleColumns = differing(atRest, billowed, 8, 0, kW / 4, 0, kH / 2);
    INFO("changed pixels " << changed << ", in the pole's upper-left quarter " << poleColumns);
    CHECK(changed > 600);
    CHECK(poleColumns < changed / 10);

    // Against the same shape baked into a plain mesh: the lit surface, its shadow on the floor and the depth agree.
    const gpu::Image8 plain = render(renderer, baked(sheet, {0.0f, 1.0f}, "baked"));
    const int lit = differing(billowed, plain, 3);
    INFO("lit frame: " << lit << " pixels differ from the baked shape");
    CHECK(lit <= static_cast<int>(kW * kH / 500));
    renderer.setAuxDebugView(rendering::AuxDebugView::Depth);
    const gpu::Image8 depthMorph = render(renderer, billow);
    const gpu::Image8 depthBaked = render(renderer, baked(sheet, {0.0f, 1.0f}, "baked_depth"));
    const gpu::Image8 depthRest = render(renderer, rest);
    renderer.setAuxDebugView(rendering::AuxDebugView::None);
    INFO("depth: " << differing(depthMorph, depthBaked, 2) << " differ from baked, " << differing(depthMorph, depthRest, 2)
                   << " from rest");
    CHECK(differing(depthMorph, depthBaked, 2) <= static_cast<int>(kW * kH / 500));
    CHECK(differing(depthMorph, depthRest, 2) > 300);
    // The shadow: where the depth is the same in both (the floor, seen past the sheet either way) the colour still
    // changes, because the sheet's shadow on the floor moved with it.
    int shadowMoved = 0;
    for (std::uint32_t y = 0; y < kH; ++y) {
        for (std::uint32_t x = 0; x < kW; ++x) {
            const bool sameDepth = std::equal(depthMorph.pixel(x, y), depthMorph.pixel(x, y) + 3, depthRest.pixel(x, y));
            const std::uint8_t* a = atRest.pixel(x, y);
            const std::uint8_t* b = billowed.pixel(x, y);
            if (sameDepth && std::abs(static_cast<int>(a[1]) - static_cast<int>(b[1])) > 8) {
                ++shadowMoved;
            }
        }
    }
    INFO("floor pixels whose shading changed: " << shadowMoved);
    CHECK(shadowMoved > 50);
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Morph targets on the GPU: zero weights draw a sheet with no morph data, and a cold renderer agrees",
          "[gpu][morph]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer warm(*ctx, shaders);
    REQUIRE(warm.init().has_value());
    testsupport::MorphSheet none;
    none.noTargets = true;
    const testsupport::MorphSheet sheet;

    scene::Scene zero = stage(sheet, "zero");
    setWeights(zero, {0.0f, 0.0f}, {0.0f, 0.0f});
    const gpu::Image8 morphZero = render(warm, zero);
    const gpu::Image8 plain = render(warm, stage(none, "none"));
    CHECK(gpu::hashImage(morphZero) == gpu::hashImage(plain));

    scene::Scene half = stage(sheet, "half");
    setWeights(half, {0.5f, 0.5f}, {0.5f, 0.5f});
    render(warm, half);
    const gpu::Image8 warmHalf = render(warm, half);
    rendering::SceneRenderer cold(*ctx, shaders);
    REQUIRE(cold.init().has_value());
    const gpu::Image8 coldHalf = render(cold, half);
    CHECK(gpu::hashImage(coldHalf) == gpu::hashImage(warmHalf));
    CHECK(gpu::hashImage(warmHalf) != gpu::hashImage(morphZero));
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Morph targets on the GPU: skin and morph compose, and a morphing sheet writes motion vectors",
          "[gpu][morph]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());

    // Skinned: the clip turns the joint a quarter about Y by 2 s while Billow comes fully on. The same shape, turned
    // by the node instead of the joint, draws the same pixels.
    testsupport::MorphSheet skinnedSheet;
    skinnedSheet.skinned = true;
    scene::Scene skinned = stage(skinnedSheet, "skinned");
    scene::SkinnedRig& rig = skinned.rigs.at(sheetOf(skinned).rig);
    rig.player.setLooping(false); // held at the clip's end rather than wrapped to its start
    rig.evaluate(2.0);
    rig.previousPalette = rig.palette;
    rig.previousWeights = rig.pose.weights;
    REQUIRE(rig.pose.weights == std::vector<float>{0.0f, 1.0f});
    sheetOf(skinned).transform.position = glm::vec3(0.0f, 1.0f, 0.0f);
    const testsupport::MorphSheet sheet;
    scene::Scene turned = stage(sheet, "turned");
    setWeights(turned, {0.0f, 1.0f}, {0.0f, 1.0f});
    sheetOf(turned).transform.rotation = glm::angleAxis(1.5707963f, glm::vec3(0, 1, 0));
    const gpu::Image8 a = render(renderer, skinned);
    const gpu::Image8 b = render(renderer, turned);
    const int apart = differing(a, b, 3);
    INFO("skin + morph against node + morph: " << apart << " pixels differ");
    CHECK(apart <= static_cast<int>(kW * kH / 500));
    scene::Scene flat = stage(sheet, "flat");
    setWeights(flat, {0.0f, 0.0f}, {0.0f, 0.0f});
    sheetOf(flat).transform.rotation = glm::angleAxis(1.5707963f, glm::vec3(0, 1, 0));
    CHECK(differing(render(renderer, flat), b, 8) > 300); // and the morph is visible in that view

    // Motion vectors: the same sheet, still (last frame's weights are this frame's) and morphing (last frame it was at
    // rest). The velocity view of the still one matches a plain mesh's; the morphing one's does not.
    renderer.setAuxDebugView(rendering::AuxDebugView::Velocity);
    scene::Scene still = stage(sheet, "still");
    setWeights(still, {0.0f, 1.0f}, {0.0f, 1.0f});
    scene::Scene moving = stage(sheet, "moving");
    setWeights(moving, {0.0f, 1.0f}, {0.0f, 0.0f});
    const auto velocity = [&](const scene::Scene& s) {
        renderer.renderToImage(s, frameAt(1), kW, kH); // a frame first, so the model history is this one's
        auto image = renderer.renderToImage(s, frameAt(2), kW, kH);
        REQUIRE(image.has_value());
        return std::move(*image);
    };
    const gpu::Image8 vStill = velocity(still);
    const gpu::Image8 vMoving = velocity(moving);
    const gpu::Image8 vBaked = velocity(baked(sheet, {0.0f, 1.0f}, "baked_velocity"));
    renderer.setAuxDebugView(rendering::AuxDebugView::None);
    const int moved = differing(vMoving, vStill, 6);
    INFO("velocity: " << moved << " pixels differ between morphing and still; still against baked "
                      << differing(vStill, vBaked, 6));
    CHECK(moved > 300);
    CHECK(differing(vStill, vBaked, 6) <= static_cast<int>(kW * kH / 500));
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Morph targets: the GPU cost at 1080p of a 10k-vertex sheet with eight targets", "[.perf][gpu][morph]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    constexpr std::uint32_t kWidth = 1920;
    constexpr std::uint32_t kHeight = 1080;
    testsupport::MorphSheet big;
    big.cols = 100;
    big.rows = 100; // 10,201 vertices
    big.targets = 8;
    big.keys = {std::vector<float>(8, 0.0f)};
    big.times = {0.0f};
    testsupport::MorphSheet bare = big;
    bare.noTargets = true;
    struct Arm {
        const char* name;
        scene::Scene scene;
    };
    std::vector<Arm> arms;
    arms.push_back({"plain mesh, no morph data", stage(bare, "perf_plain")});
    arms.push_back({"8 targets, all at zero", stage(big, "perf_zero")});
    scene::Scene eight = stage(big, "perf_eight");
    setWeights(eight, std::vector<float>(8, 0.2f), std::vector<float>(8, 0.1f));
    arms.push_back({"8 targets, all active", std::move(eight)});
    for (Arm& arm : arms) {
        arm.scene.camera.position = {1.0f, 1.5f, 3.2f};
        arm.scene.camera.target = {1.0f, 1.5f, 0.0f};
    }
    for (Arm& arm : arms) {
        rendering::SceneRenderer renderer(*ctx, shaders);
        REQUIRE(renderer.init().has_value());
        std::vector<double> frame;
        std::vector<double> scenePass;
        std::vector<double> depth;
        for (int i = 0; i < 70; ++i) {
            auto image = renderer.renderToImage(arm.scene, frameAt(static_cast<std::uint64_t>(i)), kWidth, kHeight);
            REQUIRE(image.has_value());
            if (i < 10) {
                continue;
            }
            frame.push_back(renderer.timeline().frameMs());
            scenePass.push_back(renderer.timeline().msFor("scene"));
            depth.push_back(renderer.timeline().msFor("depth"));
        }
        const auto median = [](std::vector<double> v) {
            std::sort(v.begin(), v.end());
            return v.empty() ? -1.0 : v[v.size() / 2];
        };
        std::printf("morph perf | %-28s | frame %.3f ms | scene %.3f ms | depth %.3f ms | shadows %.3f ms\n", arm.name,
                    median(frame), median(scenePass), median(depth), renderer.timeline().msForPrefix("shadow"));
    }
    CHECK(ctx->errorCount() == 0);
}

// Review frames of a real morph GLB (the Houdini and Blender chain's), played at a few moments of its first clip:
// AVGEN_MORPH_PREVIEW_GLB=<file.glb>, AVGEN_TEST_KEEP=<an existing directory>. Writes <stem>_t<ms>.png there.
TEST_CASE("Morph targets: review frames of a GLB", "[.preview][gpu][morph]") {
    const char* glb = std::getenv("AVGEN_MORPH_PREVIEW_GLB");
    const char* keep = std::getenv("AVGEN_TEST_KEEP");
    if (glb == nullptr || keep == nullptr) {
        SKIP("set AVGEN_MORPH_PREVIEW_GLB and AVGEN_TEST_KEEP");
    }
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    scene::Scene base;
    REQUIRE(assets::loadGltf(glb, base).has_value());
    REQUIRE_FALSE(base.rigs.empty());
    const auto [lo, hi] = base.bounds();
    const glm::vec3 centre = 0.5f * (lo + hi);
    const float radius = std::max(0.5f * glm::length(hi - lo), 0.5f);
    for (scene::Entity& e : base.entities) {
        e.material.baseColor = glm::vec3(0.75f, 0.2f, 0.15f);
        e.material.roughness = 0.6f;
        e.material.doubleSided = true;
    }
    base.environment.backgroundColor = glm::vec3(0.05f, 0.06f, 0.08f);
    base.environment.showSkybox = false;
    base.camera.position = centre + glm::vec3(0.9f, 0.6f, 2.0f) * radius;
    base.camera.target = centre;
    base.camera.fovYRadians = 0.8f;
    scene::PunctualLight key;
    key.type = scene::PunctualLight::Type::Directional;
    key.direction = glm::normalize(glm::vec3(-0.4f, -0.8f, -0.5f));
    key.intensity = 4.0f;
    base.addLight(key);
    const float length = base.rigs[0].clips.empty() ? 1.0f : base.rigs[0].clips[0].length();
    for (const float u : {0.0f, 0.25f, 0.5f, 0.75f}) {
        scene::Scene s = base;
        for (scene::SkinnedRig& rig : s.rigs) {
            rig.evaluate(static_cast<double>(u * length));
        }
        auto image = renderer.renderToImage(s, frameAt(1), 640, 360);
        REQUIRE(image.has_value());
        const fs::path out = fs::path(keep) / (fs::path(glb).stem().string() + "_t" +
                                                std::to_string(static_cast<int>(std::lround(u * length * 1000))) + ".png");
        REQUIRE(assets::writePng(out, image->width, image->height, image->rgba).has_value());
    }
    CHECK(ctx->errorCount() == 0);
}
