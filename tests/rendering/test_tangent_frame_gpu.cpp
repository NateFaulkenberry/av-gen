// A normal map is read in the tangent frame its UVs give, at every distance.
//
// shaders/pbr_shade.wgsl builds that frame from screen derivatives (`cotangentFrame`) and falls back to a frame from
// the position gradient alone where the UVs have no gradient (a constant UV). The test for "no gradient" was a fixed
// number, `max(|t|^2, |b|^2) < 1e-12`, and that quantity is (metres per pixel x UV per pixel)^2: it falls with the
// square of the pixel's footprint. A surface with ordinary UVs, seen close enough, dropped under it, and every pixel
// nearer than one distance read its normal map in the wrong frame. In a render the line where the frame switched sat
// at a constant distance from the camera and swept across the surface as the camera moved, so a stone's normal-mapped
// light seemed to slide, and jumped where the line went by (the stone bridge of a walk-on, frames 863 and 864).
//
// The scene: a long floor whose U runs along the view (so the position-gradient frame, whose tangent is the screen's
// x, disagrees with the UV frame by 90 degrees), a normal map tilted along U everywhere, and a low key light along the
// view. Read in the UV frame, a tilt one way faces the light and the other way faces from it, on every row; read in
// the fallback frame both tilts lean sideways and light alike. A camera walking up the floor, and stepping down as it
// goes, must see the same evenly lit floor every frame.

#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

using namespace avgen;

namespace {

constexpr std::uint32_t kSize = 256;
// The floor's UV density. Low, as a large surface with one UV island has (the bridge stone was about a quarter of a UV
// per metre at 2048 texels): at 256 px it puts the old threshold's distance a few metres from the camera, in frame.
constexpr float kUvPerMetre = 0.01f;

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

std::unique_ptr<rendering::SceneRenderer> makeRenderer(gpu::Context& ctx, gpu::ShaderLibrary& shaders) {
    auto renderer = std::make_unique<rendering::SceneRenderer>(ctx, shaders);
    REQUIRE(renderer->init().has_value());
    return renderer;
}

FrameTime frameAt(std::uint64_t index) {
    FrameTime t;
    t.frameIndex = index;
    t.renderTime = static_cast<double>(index) / 60.0;
    t.deltaTime = 1.0 / 60.0;
    return t;
}

// A floor at y = 0, x in [-20, 20], z in [-80, 8], facing up. U = z * kUvPerMetre (along the view), V = x *
// kUvPerMetre: the UV frame's tangent is +z, where the screen's x (the fallback's tangent) is +x.
scene::MeshData floorMesh() {
    scene::MeshData m;
    const glm::vec3 up{0.0f, 1.0f, 0.0f};
    const auto corner = [&](float x, float z) {
        m.vertices.push_back({{x, 0.0f, z}, up, {z * kUvPerMetre, x * kUvPerMetre}});
    };
    corner(-20.0f, -80.0f);
    corner(20.0f, -80.0f);
    corner(20.0f, 8.0f);
    corner(-20.0f, 8.0f);
    // counter-clockwise seen from above
    m.indices = {0, 3, 2, 0, 2, 1};
    return m;
}

// Every texel the same tangent-space normal: tilted by `tilt` radians along U (0 = flat).
scene::TextureData tiltedNormalMap(float tilt) {
    scene::TextureData tex;
    tex.name = "tilted-normal";
    tex.width = 16;
    tex.height = 16;
    tex.format = scene::TextureFormat::Rgba8Unorm;
    const glm::vec3 n = glm::normalize(glm::vec3(std::sin(tilt), 0.0f, std::cos(tilt)));
    tex.data.resize(static_cast<std::size_t>(tex.width) * tex.height * 4);
    for (std::size_t i = 0; i < tex.data.size(); i += 4) {
        tex.data[i + 0] = static_cast<std::uint8_t>(std::lround((n.x * 0.5f + 0.5f) * 255.0f));
        tex.data[i + 1] = static_cast<std::uint8_t>(std::lround((n.y * 0.5f + 0.5f) * 255.0f));
        tex.data[i + 2] = static_cast<std::uint8_t>(std::lround((n.z * 0.5f + 0.5f) * 255.0f));
        tex.data[i + 3] = 255;
    }
    return tex;
}

scene::Scene floorScene(float tilt, float cameraZ, float cameraY = 1.0f) {
    scene::Scene s;
    s.environment.backgroundColor = glm::vec3(0.0f);
    s.environment.showSkybox = false;
    s.environment.environmentIntensity = 0.0f;
    s.camera.position = {0.0f, cameraY, cameraZ};
    s.camera.target = {0.0f, cameraY - 1.0f, cameraZ - 6.0f};
    s.camera.fovYRadians = 0.9f;
    s.camera.nearPlane = 0.1f;
    s.camera.farPlane = 200.0f;
    const auto normalMap = s.addTexture(tiltedNormalMap(tilt));
    const auto floor = s.addMesh(floorMesh());
    auto& e = s.addEntity("floor", floor);
    e.material.baseColor = glm::vec3(0.7f);
    e.material.roughness = 1.0f;
    e.material.metallic = 0.0f;
    e.material.normalTexture.texture = normalMap;
    scene::PunctualLight key;
    key.name = "key";
    key.type = scene::PunctualLight::Type::Directional;
    key.direction = glm::normalize(glm::vec3(0.0f, -0.2f, -1.0f)); // low, along the view: along U
    key.color = glm::vec3(1.0f);
    key.intensity = 3.0f;
    key.castsShadow = false; // nothing to shadow, and no shadow map to differ between frames
    s.addLight(key);
    return s;
}

float luminance(const gpu::Image8& image, std::uint32_t x, std::uint32_t y) {
    const std::size_t i = (static_cast<std::size_t>(y) * image.width + x) * 4;
    return (0.2126f * static_cast<float>(image.rgba[i]) + 0.7152f * static_cast<float>(image.rgba[i + 1]) +
            0.0722f * static_cast<float>(image.rgba[i + 2])) /
           255.0f;
}

// The floor's rows: everything below the horizon with a margin, the middle half of the width (clear of the floor's
// side edges at every camera position used here).
constexpr std::uint32_t kFirstRow = kSize / 2 + 24;
constexpr std::uint32_t kFirstColumn = kSize / 4;
constexpr std::uint32_t kLastColumn = kSize * 3 / 4;

float rowMean(const gpu::Image8& image, std::uint32_t y) {
    float sum = 0.0f;
    for (std::uint32_t x = kFirstColumn; x < kLastColumn; ++x) {
        sum += luminance(image, x, y);
    }
    return sum / static_cast<float>(kLastColumn - kFirstColumn);
}

// The largest step between two neighbouring floor rows of one frame: a frame switch is a hard edge across the floor.
float largestRowStep(const gpu::Image8& image) {
    float worst = 0.0f;
    for (std::uint32_t y = kFirstRow + 1; y < kSize; ++y) {
        worst = std::max(worst, std::abs(rowMean(image, y) - rowMean(image, y - 1)));
    }
    return worst;
}

// The largest change of one floor row between two frames.
float largestRowChange(const gpu::Image8& a, const gpu::Image8& b) {
    float worst = 0.0f;
    for (std::uint32_t y = kFirstRow; y < kSize; ++y) {
        worst = std::max(worst, std::abs(rowMean(a, y) - rowMean(b, y)));
    }
    return worst;
}

} // namespace

TEST_CASE("a normal map is read in its UV frame at every distance, so a walk past it does not jump",
          "[gpu][normals][tangent-frame]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    auto renderer = makeRenderer(*ctx, shaders);

    // The walk: 6 frames, 4 cm forward and 3 cm down a frame (a person walking off a step at 60 fps), so the distance at
    // which a frame could switch crosses different rows from frame to frame. Every scene is bound to a named local for
    // the whole case (the renderer caches uploads against the scene's address; see test_shadow_normals_gpu.cpp).
    constexpr float kTilt = 0.6f;
    std::vector<scene::Scene> walk;
    for (int k = 0; k < 6; ++k) {
        walk.push_back(floorScene(kTilt, 3.0f - 0.04f * static_cast<float>(k), 1.0f - 0.03f * static_cast<float>(k)));
    }
    std::vector<gpu::Image8> frames;
    for (int k = 0; k < 6; ++k) {
        auto image = renderer->renderToImage(walk[static_cast<std::size_t>(k)], frameAt(static_cast<std::uint64_t>(k)),
                                             kSize, kSize);
        REQUIRE(image.has_value());
        frames.push_back(std::move(*image));
    }
    const scene::Scene opposite = floorScene(-kTilt, 3.0f);
    auto oppositeImage = renderer->renderToImage(opposite, frameAt(0), kSize, kSize);
    REQUIRE(oppositeImage.has_value());

    SECTION("the two tilts light differently on every row: no row is read in the fallback frame") {
        // The control that makes the rest mean something. In the UV frame one tilt faces the light and the other faces
        // from it, so every floor row of one is far brighter than the same row of the other; in the fallback frame both
        // lean sideways, light alike, and the ratio falls to about 1.
        float weakest = 1e9f;
        std::uint32_t weakestRow = 0;
        for (std::uint32_t y = kFirstRow; y < kSize; ++y) {
            const float a = rowMean(frames[0], y);
            const float b = rowMean(*oppositeImage, y);
            const float ratio = std::max(a, b) / std::max(std::min(a, b), 1e-4f);
            if (ratio < weakest) {
                weakest = ratio;
                weakestRow = y;
            }
        }
        INFO("weakest bright/dark row ratio between the two tilts " << weakest << " at row " << weakestRow);
        CHECK(std::max(rowMean(frames[0], kSize - 1), rowMean(*oppositeImage, kSize - 1)) > 0.05f); // lit at all
        CHECK(weakest > 1.6f);
    }

    SECTION("no edge across the floor in any frame") {
        for (std::size_t k = 0; k < frames.size(); ++k) {
            INFO("frame " << k << ": largest step between neighbouring rows " << largestRowStep(frames[k]));
            CHECK(largestRowStep(frames[k]) < 0.03f);
        }
    }

    SECTION("consecutive frames of the walk agree: the floor's light does not jump") {
        for (std::size_t k = 1; k < frames.size(); ++k) {
            const float change = largestRowChange(frames[k - 1], frames[k]);
            INFO("frames " << k - 1 << " -> " << k << ": largest change of one row " << change);
            CHECK(change < 0.03f);
        }
    }
}

TEST_CASE("the same frame of a normal-mapped walk renders identically twice", "[gpu][normals][tangent-frame]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    const scene::Scene s = floorScene(0.6f, 2.92f, 0.94f);
    auto first = makeRenderer(*ctx, shaders);
    auto a = first->renderToImage(s, frameAt(2), kSize, kSize);
    REQUIRE(a.has_value());
    auto second = makeRenderer(*ctx, shaders);
    auto b = second->renderToImage(s, frameAt(2), kSize, kSize);
    REQUIRE(b.has_value());
    REQUIRE(a->rgba.size() == b->rgba.size());
    CHECK(a->rgba == b->rgba);
}
