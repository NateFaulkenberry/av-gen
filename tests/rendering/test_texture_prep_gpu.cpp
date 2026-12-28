// ADR-3374: a render's textures are prepared off the window's thread and uploaded in pieces, and the picture is the one a
// renderer that uploads them in its first frame draws.

#include "core/time.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <memory>
#include <thread>

using namespace avgen;

namespace {

double msSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

} // namespace

TEST_CASE("A renderer's textures prepared in pieces draw the same picture, in short steps", "[gpu][texture-prep]") {
    auto created = gpu::Context::create(gpu::ContextDesc{});
    if (!created) {
        SKIP("no GPU adapter available: " << created.error().message);
    }
    gpu::Context& ctx = **created;
    gpu::ShaderLibrary shaders(ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});

    scene::Scene s;
    const scene::MeshId plane = s.addMesh(scene::makePlane(30.0f, 1));
    scene::Entity& wall = s.addEntity("wall", plane);
    wall.transform.position = glm::vec3(0.0f, 0.0f, -30.0f);
    wall.transform.rotation = glm::angleAxis(glm::radians(90.0f), glm::vec3(1.0f, 0.0f, 0.0f));
    constexpr std::uint32_t kSize = 2048;
    constexpr int kTextures = 16;
    for (int n = 0; n < kTextures; ++n) {
        scene::TextureData t;
        t.name = "big";
        t.width = t.height = kSize;
        t.format = scene::TextureFormat::Rgba8Srgb;
        t.data.resize(static_cast<std::size_t>(kSize) * kSize * 4);
        std::uint32_t seed = static_cast<std::uint32_t>(n + 1);
        for (std::uint8_t& b : t.data) {
            seed = seed * 1103515245U + 12345U;
            b = static_cast<std::uint8_t>(seed >> 16U);
        }
        const scene::TextureId id = s.addTexture(std::move(t));
        if (n == 0) {
            s.entities[0].material.baseColorTexture.texture = id;
        }
    }
    s.entities[0].material.unlit = true;
    s.camera.position = glm::vec3(0.0f);
    s.camera.target = glm::vec3(0.0f, 0.0f, -1.0f);
    s.post.bloomEnabled = false;
    FrameTime t{};
    t.renderTime = 1.0;

    rendering::SceneRenderer whole(ctx, shaders);
    REQUIRE(whole.init().has_value());
    auto beganWhole = std::chrono::steady_clock::now();
    REQUIRE(whole.renderToImage(s, t, 256, 160).has_value());
    const double wholeMs = msSince(beganWhole);
    auto expected = whole.renderToImage(s, t, 256, 160);
    REQUIRE(expected.has_value());

    rendering::SceneRenderer pieces(ctx, shaders);
    REQUIRE(pieces.init().has_value());
    std::shared_ptr<rendering::SceneMips> mips;
    double longestMs = 0.0;
    int calls = 0;
    for (bool done = false; !done && calls < 100000; ++calls) {
        const auto began = std::chrono::steady_clock::now();
        done = pieces.prepareTextures(s, mips, began + std::chrono::milliseconds(10));
        longestMs = std::max(longestMs, msSince(began));
        if (!done) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    WARN("first frame uploading " << kTextures << " textures: " << wholeMs << " ms in one; prepared in " << calls
                                  << " calls, the longest " << longestMs << " ms");
    CHECK(longestMs < 120.0); // one 2048 texture's upload, and room for a busy machine
    REQUIRE(pieces.renderToImage(s, t, 256, 160).has_value());
    auto got = pieces.renderToImage(s, t, 256, 160);
    REQUIRE(got.has_value());
    CHECK(got->rgba == expected->rgba);
}
