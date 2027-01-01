// ADR-3452: a window prepares a world before it is first drawn, a piece of a frame at a time, and the picture is the one
// a renderer that does it all in its first frame draws.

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
#include <string>
#include <string_view>
#include <thread>

using namespace avgen;

namespace {

constexpr std::uint32_t kSize = 1024;
constexpr int kTextures = 20;

// A wall wearing the first texture; `salt` makes the textures' content.
scene::Scene wallScene(std::uint32_t salt) {
    scene::Scene s;
    const scene::MeshId plane = s.addMesh(scene::makePlane(30.0f, 1));
    scene::Entity& wall = s.addEntity("wall", plane);
    wall.transform.position = glm::vec3(0.0f, 0.0f, -30.0f);
    wall.transform.rotation = glm::angleAxis(glm::radians(90.0f), glm::vec3(1.0f, 0.0f, 0.0f));
    for (int n = 0; n < kTextures; ++n) {
        scene::TextureData t;
        t.name = "texture";
        t.width = t.height = kSize;
        t.format = scene::TextureFormat::Rgba8Srgb;
        t.data.resize(static_cast<std::size_t>(kSize) * kSize * 4);
        std::uint32_t seed = salt + static_cast<std::uint32_t>(n);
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
    return s;
}

// One frame of the window: a slice of the preparation, then the rest of the frame's time.
bool slice(rendering::SceneRenderer& r, const scene::Scene& s, std::shared_ptr<rendering::WorldPrep>& prep,
           double* longestMs = nullptr, bool waiting = false) {
    const auto began = std::chrono::steady_clock::now();
    const bool done = r.prepareWorld(s, prep, began + std::chrono::milliseconds(waiting ? 30 : 4), waiting);
    if (longestMs != nullptr) {
        *longestMs = std::max(
            *longestMs, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count());
    }
    if (!done) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return done;
}

} // namespace

TEST_CASE("A world prepared in the window's slices draws the same first picture, across a change of project",
          "[gpu][world-prepare]") {
    auto created = gpu::Context::create(gpu::ContextDesc{});
    if (!created) {
        SKIP("no GPU adapter available: " << created.error().message);
    }
    gpu::Context& ctx = **created;
    gpu::ShaderLibrary shaders(ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    FrameTime t{};
    t.renderTime = 1.0;

    scene::Scene first = wallScene(1);
    const scene::Scene second = wallScene(1000);

    rendering::SceneRenderer whole(ctx, shaders);
    REQUIRE(whole.init().has_value());
    const auto expected = whole.renderToImage(second, t, 256, 160);
    REQUIRE(expected.has_value());

    rendering::SceneRenderer pieces(ctx, shaders);
    REQUIRE(pieces.init().has_value());
    CHECK_FALSE(pieces.worldPrepared(first));
    std::shared_ptr<rendering::WorldPrep> prep;
    // Halfway into one project...
    int calls = 0;
    while ((!prep || rendering::SceneRenderer::worldPrepStats(*prep).uploaded < 3) && calls++ < 100000) {
        REQUIRE_FALSE(slice(pieces, first, prep));
    }
    const std::size_t had = rendering::SceneRenderer::worldPrepStats(*prep).uploaded;
    REQUIRE(had >= 3);
    // ...the preparation stands where it stood: the next slice goes on and does not start over.
    static_cast<void>(slice(pieces, first, prep));
    CHECK(rendering::SceneRenderer::worldPrepStats(*prep).uploaded >= had);
    CHECK(rendering::SceneRenderer::worldPrepStats(*prep).chainsBuilt <= kTextures);
    // The project is closed while workers build, and its scene goes away.
    first = scene::Scene{};
    double longestMs = 0.0;
    bool done = false;
    for (calls = 0; !done && calls < 100000; ++calls) {
        done = slice(pieces, second, prep, &longestMs);
    }
    REQUIRE(done);
    CHECK(pieces.worldPrepared(second));
    CHECK(rendering::SceneRenderer::worldPrepStats(*prep).chainsBuilt == kTextures);
    CHECK(rendering::SceneRenderer::worldPrepStats(*prep).uploaded == kTextures);
    WARN("prepared " << kTextures << " textures of " << kSize << " in " << calls << " slices, the longest " << longestMs
                     << " ms; " << rendering::SceneRenderer::worldPrepStats(*prep).bytes / (1 << 20) << " MB");
    CHECK(longestMs < 100.0); // one texture's upload, and room for a busy machine
    const auto got = pieces.renderToImage(second, t, 256, 160);
    REQUIRE(got.has_value());
    CHECK(got->rgba == expected->rgba);
}

TEST_CASE("A prepared world holds compressed textures only, and draws what a first view draws once they are in",
          "[gpu][world-prepare]") {
    auto created = gpu::Context::create(gpu::ContextDesc{});
    if (!created) {
        SKIP("no GPU adapter available: " << created.error().message);
    }
    gpu::Context& ctx = **created;
    if (!ctx.capabilities().textureCompressionAstc) {
        SKIP("the adapter has no ASTC");
    }
    gpu::ShaderLibrary shaders(ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    const std::filesystem::path cache =
        std::filesystem::temp_directory_path() /
        ("avgen-world-prepare-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    rendering::TextureCompressionSettings tc;
    tc.enabled = true;
    tc.cacheDir = cache;
    FrameTime t{};
    t.renderTime = 1.0;
    const scene::Scene s = wallScene(7);

    // Today's way: the first frame asks for the encodes, and a later one draws them.
    rendering::SceneRenderer whole(ctx, shaders);
    REQUIRE(whole.init().has_value());
    whole.setTextureCompression(tc);
    REQUIRE(whole.renderToImage(s, t, 256, 160).has_value());
    whole.waitForTextureCompression();
    const auto expected = whole.renderToImage(s, t, 256, 160);
    REQUIRE(expected.has_value());
    REQUIRE(whole.textureCompressionStats().compressedTextures == kTextures);

    // Prepared with nobody waiting: first from an empty cache (it waits for the encoder), then from the files.
    for (const char* from : {"an empty cache", "the cache files"}) {
        INFO(from);
        const bool empty = std::string_view(from) == "an empty cache";
        rendering::TextureCompressionSettings own = tc;
        if (empty) {
            own.cacheDir = cache / "second";
        }
        rendering::SceneRenderer pieces(ctx, shaders);
        REQUIRE(pieces.init().has_value());
        pieces.setTextureCompression(own);
        std::shared_ptr<rendering::WorldPrep> prep;
        bool done = false;
        for (int calls = 0; !done && calls < 200000; ++calls) {
            done = slice(pieces, s, prep);
        }
        REQUIRE(done);
        const auto held = pieces.textureCompressionStats();
        CHECK(held.compressedTextures == kTextures);
        CHECK(held.materialTextureBytes < whole.textureCompressionStats().materialTextureBytes + (1U << 20U));
        CHECK(rendering::SceneRenderer::worldPrepStats(*prep).chainsBuilt == 0);
        const auto got = pieces.renderToImage(s, t, 256, 160);
        REQUIRE(got.has_value());
        CHECK(got->rgba == expected->rgba);
    }

    // Somebody waiting, and nothing cached: it does not wait for the encoder.
    rendering::TextureCompressionSettings none = tc;
    none.cacheDir = cache / "third";
    rendering::SceneRenderer clicked(ctx, shaders);
    REQUIRE(clicked.init().has_value());
    clicked.setTextureCompression(none);
    std::shared_ptr<rendering::WorldPrep> prep;
    bool done = false;
    for (int calls = 0; !done && calls < 200000; ++calls) {
        done = slice(clicked, s, prep, nullptr, true);
    }
    REQUIRE(done);
    clicked.waitForTextureCompression();
    clicked.pollCompressedTextures();
    CHECK(clicked.textureCompressionStats().compressedTextures == kTextures);
    const auto got = clicked.renderToImage(s, t, 256, 160);
    REQUIRE(got.has_value());
    CHECK(got->rgba == expected->rgba);
    std::error_code ec;
    std::filesystem::remove_all(cache, ec);
}
