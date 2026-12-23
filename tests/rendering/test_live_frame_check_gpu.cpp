// ADR-3060 and ADR-3061: the live editor's frame is split into command buffers, and a frame the GPU did not run is
// counted as a GPU error instead of freezing the window with "GPU errors: 0".
//
// The abort itself cannot be ordered up in a test (it takes macOS's watchdog), so it is faked the way ADR-2700's test
// fakes it: a buffer the frame recorded is never submitted, which is what the GPU's discard looks like to the process.

#include "app/render_state.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/live_frame_check.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/cloud_renderer.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <memory>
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

// Polls until `frames` frames have been checked (the maps land on the device's timeline, not at once).
gpu::LiveFrameCheck::Report pollUntil(gpu::Context& ctx, gpu::LiveFrameCheck& check, std::uint32_t frames) {
    gpu::LiveFrameCheck::Report total;
    for (int i = 0; i < 2000 && total.checked < frames; ++i) {
        ctx.waitForQueue();
        const gpu::LiveFrameCheck::Report r = check.poll();
        total.checked += r.checked;
        total.notRun += r.notRun;
        if (total.missing.empty()) {
            total.missing = r.missing;
        }
    }
    return total;
}

scene::Scene cloudScene() {
    scene::Scene s;
    s.camera.position = {0.0f, 300.0f, 0.0f};
    s.camera.target = {0.0f, 150.0f, -2000.0f};
    s.camera.fovYRadians = 0.87f;
    s.camera.nearPlane = 0.5f;
    s.camera.farPlane = 60000.0f;
    s.clouds.sea.enabled = true;
    s.clouds.sea.base = -300.0f;
    s.clouds.sea.top = 0.0f;
    s.clouds.sea.coverage = 0.6f;
    s.clouds.sea.density = 2.0f;
    s.clouds.extinction = 0.02f;
    s.clouds.lightIntensity = 0.5f;
    s.clouds.resolution = 1.0f;
    s.clouds.steps = 96;
    s.clouds.lightSteps = 6;
    s.clouds.temporal = 0.0f;
    return s;
}

} // namespace

TEST_CASE("a live frame whose buffer the GPU did not run is a GPU error, named", "[gpu][adr3061]") {
    auto ctx = makeContext();
    gpu::LiveFrameCheck check(*ctx);
    // A frame as the live editor submits it: split buffers stamped into the ledger, then the final one, armed.
    const auto frame = [&](bool dropMiddle, bool dropFinal) {
        wgpu::CommandEncoder a = ctx->device().CreateCommandEncoder();
        wgpu::CommandBuffer shadows = ctx->finishStamped(a, "shadows");
        wgpu::CommandEncoder b = ctx->device().CreateCommandEncoder();
        wgpu::CommandBuffer scene = ctx->finishStamped(b, "scene");
        wgpu::CommandEncoder c = ctx->device().CreateCommandEncoder();
        REQUIRE(check.arm(c, "editor frame"));
        wgpu::CommandBuffer last = c.Finish();
        ctx->submit(shadows);
        if (!dropMiddle) {
            ctx->submit(scene);
        }
        if (!dropFinal) {
            ctx->queue().Submit(1, &last);
        }
        check.submitted();
        return pollUntil(*ctx, check, 1);
    };
    const auto ran = frame(false, false);
    CHECK(ran.checked == 1);
    CHECK(ran.notRun == 0);
    CHECK(ctx->errorCount() == 0);

    const auto middle = frame(true, false); // a hang discarded one of the split buffers; the final one still ran
    CHECK(middle.notRun == 1);
    CHECK(middle.missing == "scene");
    CHECK(ctx->errorCount() == 1);

    const auto final = frame(false, true); // the final buffer itself (and the ledger copy in it) was ignored
    CHECK(final.notRun == 1);
    CHECK(final.missing.find("editor frame") != std::string::npos);
    CHECK(ctx->errorCount() == 2);
    CHECK(check.stats().consecutiveNotRun == 2);

    const auto again = frame(false, false); // the next frame that runs is clean, and the run of failures ends
    CHECK(again.notRun == 0);
    CHECK(check.stats().consecutiveNotRun == 0);
    CHECK(ctx->errorCount() == 2);
}

// 2026-12-23: one frame of the window was discarded while another process had the GPU, and every render of the process
// after it was refused at start for an error that was not its own.
TEST_CASE("a renderer starts and draws after a window frame the GPU did not run", "[gpu][renderer][adr3274]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    gpu::LiveFrameCheck check(*ctx);
    wgpu::CommandEncoder lost = ctx->device().CreateCommandEncoder();
    REQUIRE(check.arm(lost, "editor frame"));
    check.submitted(); // never submitted: what a discarded buffer looks like
    REQUIRE(pollUntil(*ctx, check, 1).notRun == 1);
    REQUIRE(ctx->errorCount() == 1); // still in the run's count, and its exit code

    rendering::SceneRenderer renderer(*ctx, shaders);
    const auto ready = renderer.init();
    INFO((ready ? std::string() : ready.error().message));
    REQUIRE(ready.has_value());
    FrameTime t{};
    t.renderTime = 1.0;
    t.frameIndex = 30;
    CHECK(renderer.renderToImage(cloudScene(), t, 64, 36).has_value());
    CHECK(ctx->errorCount() == 1);
}

TEST_CASE("with every slot in flight a frame goes unarmed, and its buffers are proved by the next", "[gpu][adr3061]") {
    auto ctx = makeContext();
    gpu::LiveFrameCheck check(*ctx, 1);
    wgpu::CommandEncoder first = ctx->device().CreateCommandEncoder();
    REQUIRE(check.arm(first, "frame 1"));
    wgpu::CommandBuffer f1 = first.Finish();
    ctx->queue().Submit(1, &f1);
    check.submitted();
    // frame 2 with its single slot still mapping: unarmed, and its split buffer -- never submitted -- stays in the ledger
    wgpu::CommandEncoder split = ctx->device().CreateCommandEncoder();
    wgpu::CommandBuffer dropped = ctx->finishStamped(split, "frame 2 scene");
    wgpu::CommandEncoder second = ctx->device().CreateCommandEncoder();
    CHECK_FALSE(check.arm(second, "frame 2"));
    wgpu::CommandBuffer f2 = second.Finish();
    ctx->queue().Submit(1, &f2);
    check.submitted();
    CHECK(check.stats().unarmed == 1);
    CHECK(pollUntil(*ctx, check, 1).notRun == 0);
    // frame 3 claims what frame 2 left
    wgpu::CommandEncoder third = ctx->device().CreateCommandEncoder();
    REQUIRE(check.arm(third, "frame 3"));
    wgpu::CommandBuffer f3 = third.Finish();
    ctx->queue().Submit(1, &f3);
    check.submitted();
    const auto r = pollUntil(*ctx, check, 1);
    CHECK(r.notRun == 1);
    CHECK(r.missing == "frame 2 scene");
    CHECK(ctx->errorCount() == 1);
}

TEST_CASE("the live editor's renderer splits a cloud frame and every buffer of it is proved", "[gpu][renderer][clouds][adr3060]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    constexpr std::uint32_t W = 320, H = 180;
    const scene::Scene s = cloudScene();
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    // How Application configures its renderer for a windowed editor (no capture, no A/B arm).
    renderer.setSplitSubmissions(app::liveSplitsSubmissions(/*headless*/ false, /*captureUi*/ false, /*abArmOff*/ false));
    gpu::LiveFrameCheck check(*ctx);

    wgpu::TextureDescriptor td{};
    td.size = {W, H, 1};
    td.format = wgpu::TextureFormat::BGRA8Unorm;
    td.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc;
    const wgpu::Texture target = ctx->device().CreateTexture(&td);
    const gpu::TargetView view{target.CreateView(), td.format, W, H};

    for (std::uint64_t f = 0; f < 3; ++f) {
        FrameTime t{};
        t.renderTime = 1.0 + static_cast<double>(f) / 60.0;
        t.frameIndex = 30 + f;
        wgpu::CommandEncoder encoder = ctx->device().CreateCommandEncoder();
        REQUIRE(renderer.render(encoder, s, t, view).has_value());
        // ADR-2445's split points and ADR-2710's timed cloud bands: never one buffer for the whole frame.
        CHECK(renderer.frameSubmissions() > 1);
        CHECK(renderer.clouds().marchBandMs() > 0.0);
        REQUIRE(check.arm(encoder, "editor frame"));
        wgpu::CommandBuffer commands = encoder.Finish();
        ctx->queue().Submit(1, &commands);
        check.submitted();
    }
    const auto r = pollUntil(*ctx, check, 3);
    CHECK(r.checked == 3);
    CHECK(r.notRun == 0);
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("a live cloud march is timed only when the work budget bands it", "[gpu][renderer][clouds][adr3064]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    constexpr std::uint32_t W = 160, H = 90;
    const scene::Scene s = cloudScene();
    rendering::SceneRenderer live(*ctx, shaders);
    REQUIRE(live.init().has_value());
    live.setSplitSubmissions(true);
    live.setLiveMarchTiming(true);
    rendering::SceneRenderer render(*ctx, shaders); // a render's renderer: split, every march timed (ADR-2710)
    REQUIRE(render.init().has_value());
    render.setSplitSubmissions(true);

    for (std::uint64_t f = 0; f < 6; ++f) {
        FrameTime t{};
        t.renderTime = 1.0 + static_cast<double>(f) / 30.0; // time moves, so every frame marches
        t.frameIndex = 30 + f;
        if (f == 3) { // a heavy march: the budget bands it, and then the live march is timed as a render's is
            live.clouds().setMarchUnitsPerSubmit(std::uint64_t{W} * H * 96 * 7 / 4 + 1);
        }
        auto a = live.renderToImage(s, t, W, H);
        REQUIRE(a.has_value());
        REQUIRE_FALSE(live.clouds().lastMarchSkipped());
        INFO("frame " << f);
        if (f < 3) {
            CHECK_FALSE(live.clouds().lastMarchTimed()); // the budget keeps this march whole: one pass, never waited
            CHECK(live.clouds().lastMarchBands() == 1);
        } else {
            CHECK(live.clouds().lastMarchTimed());
            CHECK(live.clouds().lastMarchBands() > 1);
        }
        auto b = render.renderToImage(s, t, W, H);
        REQUIRE(b.has_value());
        CHECK(render.clouds().lastMarchTimed());
        CHECK(gpu::hashImage(*a) == gpu::hashImage(*b)); // the picture does not depend on the submission
    }
    CHECK(ctx->errorCount() == 0);
}
