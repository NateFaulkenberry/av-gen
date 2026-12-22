// ADR-3159: a model animated by plain glTF nodes, drawn by the GPU. The arm's child box is drawn where the clip puts
// it: standing out to the right before the cue, up above the origin after the quarter turn; a fresh engine and
// renderer sought straight to a moment in the turn draw the pixels the played run drew; the box no animation touches
// draws the same pixels throughout.
#include "app/engine.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/composition.hpp"
#include "seq/sequence.hpp"
#include "support/node_animation_fixture.hpp"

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
        actor.id = "gate";
        actor.node = "gate";
        actor.clips.push_back(seq::ClipCue{.timeSeconds = 1.0, .clip = "Swing", .playback = seq::ClipPlayback::Once});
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
        s.camera.position = {1.0f, 1.0f, 12.0f};
        s.camera.target = {1.0f, 1.0f, 0.0f};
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

TEST_CASE("Node animation on the GPU: the arm's child is drawn where the clip puts it, and a seek draws what play drew",
          "[gpu][node-animation][adr3159]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const fs::path dir = fs::temp_directory_path() / ("avgen_node_anim_gpu_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    testsupport::writeNodeAnimationGlb(dir / "gate.glb");
    const fs::path scenePath = dir / "gate.scene.json";
    std::ofstream(scenePath) << R"({"format": "avgen-scene", "version": 1, "name": "gate",
        "nodes": [{"name": "gate", "kind": "gltf", "asset": "gate.glb",
                   "animation": {"state": "Swing", "speed": 0}}]})";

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
            during = played.draw(renderer); // 1.5 s: half way through the turn
        }
    }
    const gpu::Image8 after = played.draw(renderer); // 2.5 s: the clip has ended and holds its last frame

    // At 10.7 px a unit in this view the child box stands at x 86..97, y 66..77 at rest and at x 64..75, y 44..55 once
    // turned a quarter. The arm's own box and the others lie elsewhere.
    const int restBefore = lit(before, 86, 97, 66, 77);
    const int restAfter = lit(after, 86, 97, 66, 77);
    const int turnedBefore = lit(before, 64, 75, 44, 55);
    const int turnedAfter = lit(after, 64, 75, 44, 55);
    INFO("child at rest region " << restBefore << " -> " << restAfter << ", turned region " << turnedBefore << " -> "
                                 << turnedAfter);
    CHECK(restBefore > 80);
    CHECK(restAfter < 20);
    CHECK(turnedBefore < 20);
    CHECK(turnedAfter > 80);
    // The box no animation moves (node "post", 5 m out on the right) is the same pixels before and after.
    CHECK(lit(before, 112, kW, 0, kH) > 50);
    CHECK(lit(before, 112, kW, 0, kH) == lit(after, 112, kW, 0, kH));
    CHECK(gpu::hashImage(before) != gpu::hashImage(after));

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
