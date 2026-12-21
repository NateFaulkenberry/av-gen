// ADR-3149: rigid pieces from Houdini, as the skinned model Blender makes of them, drawn by the GPU. The falling piece
// is drawn where its joint puts it: before the cue it stands, after the clip it is down; the piece that does not move
// draws the same pixels throughout; and a fresh engine and renderer sought straight to a moment in the fall draw the
// pixels the played run drew.
#include "app/engine.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/composition.hpp"
#include "seq/sequence.hpp"
#include "support/rigid_pieces_fixture.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <memory>
#include <unistd.h>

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

constexpr std::uint32_t kW = 160;
constexpr std::uint32_t kH = 120;

struct Run {
    explicit Run(const fs::path& scenePath) {
        REQUIRE(engine.loadComposition(scenePath).has_value());
        seq::Sequence piece = engine.sequence();
        seq::Actor actor;
        actor.id = "rubble";
        actor.node = "rubble";
        actor.clips.push_back(seq::ClipCue{.timeSeconds = 1.0, .clip = "Play", .playback = seq::ClipPlayback::Once});
        piece.actors.push_back(actor);
        REQUIRE(engine.setSequence(piece).has_value());
        engine.setViewport(kW, kH);
    }
    void step(double t, std::uint64_t frame) {
        FrameTime time{};
        time.renderTime = t;
        time.deltaTime = frame == 0 ? 0.0 : 1.0 / 30.0;
        time.frameIndex = frame;
        engine.update(time);
        last = time;
    }
    // The engine's scene through a fixed camera, the boxes unlit and white on black.
    gpu::Image8 draw(rendering::SceneRenderer& renderer) {
        scene::Scene s = engine.scene();
        s.camera.position = {0.0f, -0.8f, 7.0f};
        s.camera.target = {0.0f, -0.8f, 0.0f};
        s.camera.fovYRadians = 0.87266f;
        s.environment.backgroundColor = glm::vec3(0.0f);
        s.environment.showSkybox = false;
        for (auto& e : s.entities) {
            e.material.unlit = true;
            e.material.baseColor = glm::vec3(0.8f);
        }
        renderer.resetTemporalHistory();
        auto image = renderer.renderToImage(s, last, kW, kH);
        REQUIRE(image.has_value());
        return std::move(*image);
    }
    app::Engine engine{app::EngineMode::Offline};
    FrameTime last{};
};

int lit(const gpu::Image8& img, std::uint32_t x0, std::uint32_t x1, std::uint32_t y0, std::uint32_t y1) {
    int n = 0;
    for (std::uint32_t y = y0; y < y1; ++y) {
        for (std::uint32_t x = x0; x < x1; ++x) {
            n += img.rgba[(static_cast<std::size_t>(y) * img.width + x) * 4] > 60 ? 1 : 0;
        }
    }
    return n;
}

} // namespace

TEST_CASE("Rigid pieces on the GPU: the falling piece is drawn where its joint is, and a seek draws what play drew",
          "[gpu][rigid-pieces][adr3149]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const fs::path dir = fs::temp_directory_path() / ("avgen_rigid_pieces_gpu_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    testsupport::writePiecesGlb(dir / "art/out/rubble.glb");
    const fs::path scenePath = dir / "rubble.scene.json";
    std::ofstream(scenePath) << R"({"format": "avgen-scene", "version": 1, "name": "rubble",
        "nodes": [{"name": "rubble", "kind": "gltf", "asset": "art/out/rubble.glb",
                   "animation": {"state": "Play", "speed": 0}}]})";

    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    Run played(scenePath);
    gpu::Image8 before;
    gpu::Image8 during;
    for (int k = 0; k <= 75; ++k) { // 30 fps to 2.5 s
        played.step(k / 30.0, static_cast<std::uint64_t>(k));
        if (k == 15) {
            before = played.draw(renderer); // 0.5 s: before the cue
        } else if (k == 45) {
            during = played.draw(renderer); // 1.5 s: half way through the clip
        }
    }
    const gpu::Image8 after = played.draw(renderer); // 2.5 s: the clip has ended and holds its last frame

    // The right half holds piece_1. Its upper band (where it stands at rest) is lit before and empty after; its lower
    // band (2 m down) the other way round. The left half (piece_0, which never moves) is the same in all three.
    const std::uint32_t mid = kW / 2;
    const int restBefore = lit(before, mid + 4, kW, 20, 60);
    const int restAfter = lit(after, mid + 4, kW, 20, 60);
    const int downBefore = lit(before, mid + 4, kW, 70, kH);
    const int downAfter = lit(after, mid + 4, kW, 70, kH);
    INFO("piece_1 at rest band " << restBefore << " -> " << restAfter << ", fallen band " << downBefore << " -> "
                                 << downAfter);
    CHECK(restBefore > 100);
    CHECK(restAfter < restBefore / 4);
    CHECK(downAfter > downBefore + 100);
    CHECK(lit(before, 0, mid - 4, 0, kH) == lit(after, 0, mid - 4, 0, kH));

    // A fresh engine and renderer sought straight to 1.5 s draw the same pixels.
    rendering::SceneRenderer fresh(*ctx, shaders);
    REQUIRE(fresh.init().has_value());
    Run sought(scenePath);
    sought.step(1.5, 45);
    const gpu::Image8 jumped = sought.draw(fresh);
    CHECK(gpu::hashImage(jumped) == gpu::hashImage(during));
    CHECK(ctx->errorCount() == 0);
    fs::remove_all(dir);
}
