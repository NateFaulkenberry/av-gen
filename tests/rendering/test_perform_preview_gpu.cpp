// ADR-2424 (Studio UI overhaul, Phase F, piece F-4): the Perform output preview on the GPU.
//
//   * the copy is the live target, downscaled (four coloured quadrants land in four quadrants)
//   * its cost: 600 refreshes of a 1920x1080 target, the CPU time to encode and submit plus the pass's GPU time, against
//     the 0.2 ms budget; the median and p99 are printed so the gate log keeps them
//   * the over-budget fallback: a budget the preview cannot meet latches it off, and the refreshes stop
//
// Skipped without an adapter.
#include "app/perform_preview.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/output_mapper.hpp"
#include "ui/studio/perform_preview.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <stdlib.h>
#include <thread>
#include <vector>

using namespace avgen;
namespace st = avgen::ui::studio;

namespace {

constexpr std::uint32_t kW = 1920;
constexpr std::uint32_t kH = 1080;

struct Fixture {
    std::unique_ptr<gpu::Context> ctx;
    std::unique_ptr<gpu::ShaderLibrary> shaders;
    std::unique_ptr<rendering::OutputMapper> mapper;
    wgpu::Texture target; // the "live target": four quadrants, red green / blue white
    wgpu::TextureView targetView;

    Fixture() {
        static bool logInit = false;
        if (!logInit) {
            log::init(log::Level::Warn);
            logInit = true;
        }
        auto c = gpu::Context::create(gpu::ContextDesc{});
        if (!c) {
            SKIP("no GPU adapter available: " << c.error().message);
        }
        ctx = std::move(*c);
        shaders = std::make_unique<gpu::ShaderLibrary>(*ctx, std::vector<std::filesystem::path>{AVGEN_SHADER_SOURCE_DIR});
        mapper = std::make_unique<rendering::OutputMapper>(*ctx, *shaders);
        REQUIRE(mapper->init().has_value());
        wgpu::TextureDescriptor desc{};
        desc.label = "preview-test-target";
        desc.size = {kW, kH, 1};
        desc.format = wgpu::TextureFormat::BGRA8Unorm;
        desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
        target = ctx->device().CreateTexture(&desc);
        std::vector<std::uint8_t> px(static_cast<std::size_t>(kW) * kH * 4);
        for (std::uint32_t y = 0; y < kH; ++y) {
            for (std::uint32_t x = 0; x < kW; ++x) {
                std::uint8_t* p = px.data() + (static_cast<std::size_t>(y) * kW + x) * 4; // B G R A
                const bool right = x >= kW / 2;
                const bool bottom = y >= kH / 2;
                p[0] = (bottom && !right) || (bottom && right) ? 255 : 0;       // blue: the bottom row
                p[1] = (!bottom && right) || (bottom && right) ? 255 : 0;       // green: right column
                p[2] = (!bottom && !right) || (bottom && right) ? 255 : 0;      // red: top-left
                p[3] = 255;
            }
        }
        wgpu::TexelCopyTextureInfo dst{};
        dst.texture = target;
        wgpu::TexelCopyBufferLayout layout{};
        layout.bytesPerRow = kW * 4;
        layout.rowsPerImage = kH;
        wgpu::Extent3D extent{kW, kH, 1};
        ctx->queue().WriteTexture(&dst, px.data(), px.size(), &layout, &extent);
        targetView = target.CreateView();
    }
};

} // namespace

TEST_CASE("the preview is the live target, downscaled", "[gpu][perform][preview]") {
    Fixture f;
    app::PerformPreview preview(*f.ctx, *f.mapper);
    CHECK_FALSE(preview.hasFrame());
    CHECK(preview.textureId() == 0);
    const auto r = preview.refresh(f.targetView, kW, kH);
    REQUIRE(r.encoded);
    CHECK(r.resized);
    CHECK(preview.hasFrame());
    CHECK(preview.textureId() != 0);
    CHECK(preview.width() == 640);
    CHECK(preview.height() == 360);
    auto image = gpu::readTexture8(*f.ctx, preview.texture(), preview.width(), preview.height(), true);
    REQUIRE(image.has_value());
    const auto at = [&](std::uint32_t x, std::uint32_t y) { return image->rgba.data() + (static_cast<std::size_t>(y) * image->width + x) * 4; };
    const std::uint8_t* tl = at(160, 90);   // red
    const std::uint8_t* tr = at(480, 90);   // green
    const std::uint8_t* bl = at(160, 270);  // blue
    const std::uint8_t* br = at(480, 270);  // white
    CHECK((tl[0] > 200 && tl[1] < 50 && tl[2] < 50));
    CHECK((tr[0] < 50 && tr[1] > 200 && tr[2] < 50));
    CHECK((bl[0] < 50 && bl[1] < 50 && bl[2] > 200));
    CHECK((br[0] > 200 && br[1] > 200 && br[2] > 200));
    // A second refresh at the same size keeps the texture: ImGui's cached bind group stays valid.
    const auto again = preview.refresh(f.targetView, kW, kH);
    CHECK(again.encoded);
    CHECK_FALSE(again.resized);
}

namespace {
// One-minute load average, or -1 when the platform will not say. The budget is wall-clock encode+submit time (the same
// number the runtime latch reads), so it is only meaningful when the cores are not oversubscribed (ADR-2501).
double loadAverage1() {
    double load[1] = {-1.0};
    return getloadavg(load, 1) == 1 ? load[0] : -1.0;
}
} // namespace

TEST_CASE("the preview costs 0.2 ms or less per refresh, median over 600 refreshes", "[gpu][perform][preview][perf]") {
    Fixture f;
    const double loadBefore = loadAverage1();
    app::PerformPreview preview(*f.ctx, *f.mapper, /*gpuTiming=*/true);
    constexpr int kRefreshes = 600;
    // Warm-up: pipeline creation and the first timeline slots are not the steady state.
    for (int i = 0; i < 30; ++i) {
        (void)preview.refresh(f.targetView, kW, kH);
        preview.collect();
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    std::vector<double> cpu, gpuTimes, total;
    for (int i = 0; i < kRefreshes; ++i) {
        const auto r = preview.refresh(f.targetView, kW, kH);
        REQUIRE(r.encoded);
        preview.collect();
        double ms = -1.0;
        const double lastGpu = preview.takeGpuMs(ms) ? ms : -1.0;
        cpu.push_back(r.cpuMs);
        if (lastGpu >= 0.0) {
            gpuTimes.push_back(lastGpu);
        }
        total.push_back(r.cpuMs + std::max(0.0, preview.gpuMs()));
        std::this_thread::sleep_for(std::chrono::milliseconds(4)); // the show's own frames are in between
    }
    const st::CostSummary c = st::summarise(cpu);
    const st::CostSummary g = st::summarise(gpuTimes);
    const st::CostSummary t = st::summarise(total);
    std::printf("perform preview cost over %d refreshes of %ux%u -> %ux%u\n"
                "  cpu (encode+finish+submit): median %.4f ms, p99 %.4f ms\n"
                "  gpu (the pass):             median %.4f ms, p99 %.4f ms  (%zu timed)\n"
                "  total per refresh:          median %.4f ms, p99 %.4f ms\n",
                kRefreshes, kW, kH, preview.width(), preview.height(), c.median, c.p99, g.median, g.p99, g.samples, t.median,
                t.p99);
    // A wall-clock cost is only the preview's own when the machine is not oversubscribed: the two failures (0.358 and
    // 0.40 ms) came at load ~11 on 12 cores, so "under the core count" is not quiet enough (ADR-2501). The numbers above are
    // always printed; the budget is asserted when the load average was under half the core count before and after the run.
    const double loadAfter = loadAverage1();
    const double cores = static_cast<double>(std::max(1u, std::thread::hardware_concurrency()));
    const double quietBelow = cores / 2.0;
    const bool quiet = loadBefore >= 0.0 && loadAfter >= 0.0 && loadBefore < quietBelow && loadAfter < quietBelow;
    if (quiet) {
        CHECK(t.median <= st::kPreviewBudgetMs);
    } else {
        WARN("perform preview budget not asserted: load average " << loadBefore << " -> " << loadAfter << " (quiet is under " << quietBelow
                                                                  << "); median " << t.median << " ms");
    }
    // The p99 is reported, not gated: one hitch in a hundred is the OS, not the preview; the budget's rule is the median.
    if (f.ctx->capabilities().timestampQuery) {
        CHECK(g.samples > 100); // the timing really ran
    }
}

TEST_CASE("over budget: the preview latches off and stops refreshing", "[gpu][perform][preview]") {
    Fixture f;
    app::PerformPreview preview(*f.ctx, *f.mapper);
    st::PreviewBudget budget(/*budgetMs=*/0.00001); // a budget no refresh can meet
    std::uint64_t frame = 0;
    std::uint64_t refreshed = 0;
    st::PreviewInputs in;
    for (; frame < 400; ++frame) {
        in.hasFrame = preview.hasFrame();
        in.overBudget = budget.over();
        const st::PreviewDecision d = st::decidePreview(in);
        if (d.mode == st::PreviewMode::OverBudget) {
            break;
        }
        if (d.shouldRefresh(frame)) {
            const auto r = preview.refresh(f.targetView, kW, kH);
            REQUIRE(r.encoded);
            budget.add(r.cpuMs);
            ++refreshed;
        }
    }
    REQUIRE(budget.over());
    CHECK(refreshed == st::kPreviewWindow); // it is judged after one full window, not before
    CHECK(frame < 400);
    // From here on the decision is the placeholder, and nothing is refreshed.
    in.hasFrame = true;
    in.overBudget = true;
    const st::PreviewDecision d = st::decidePreview(in);
    CHECK(d.mode == st::PreviewMode::OverBudget);
    CHECK_FALSE(st::previewPlaceholder(d).empty());
    for (std::uint64_t i = 0; i < 20; ++i) {
        CHECK_FALSE(d.shouldRefresh(frame + i));
    }
    // And the picture on an external output wins over everything: no refresh, the output's number.
    in.overBudget = false;
    in.outputsOpen = 1;
    in.firstOutputNumber = 3;
    const st::PreviewDecision onOut = st::decidePreview(in);
    CHECK(st::previewPlaceholder(onOut) == "picture is on output 3");
    CHECK_FALSE(onOut.shouldRefresh(0));
}
