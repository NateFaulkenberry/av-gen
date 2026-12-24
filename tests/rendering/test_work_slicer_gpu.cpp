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
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <filesystem>
#include <memory>
#include <string>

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

} // namespace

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
    banded.slicer().forceRows(18); // not a divisor of every target: the last band is short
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

TEST_CASE("the example projects draw the same in bands", "[gpu][renderer][slices][examples][adr3274]") {
#ifndef AVGEN_SOURCE_DIR
    SKIP("AVGEN_SOURCE_DIR not defined");
#else
    const std::string project = GENERATE(as<std::string>{}, "chamber/chamber.json", "hyperspace/hyperspace.json",
                                         "temple/temple.json", "helix/helix.json", "constellation/constellation.json",
                                         "gpu-regression/echo-field.json", "gpu-regression/endless-meadow.json",
                                         "gpu-regression/mycelium.json");
    const fs::path file = fs::path(AVGEN_SOURCE_DIR) / "examples" / project;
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
    banded.slicer().forceRows(30);
    FixedStepClock clock(30.0);
    engine.seekSeconds(4.0);
    constexpr std::uint32_t W = 320, H = 180;
    engine.setViewport(W, H);
    for (int f = 0; f < 4; ++f) {
        const FrameTime t = engine.tick(clock);
        engine.update(t);
        const rendering::ShaderFrameInputs inputs{&engine.shaderLayers(),
                                                  engine.hasFrame() ? &engine.latestFrame() : nullptr, engine.barPhase()};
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
