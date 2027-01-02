// Pictures of the results panel's Final and Preview labels (ADR-3448), over a bright and a dark picture, in both themes:
// AVGEN_LOOK_DIR=<folder> avgen_render_tests '[final-label-look]'. The pictures in it are made here.

#include "rendering/imgui_errors.hpp"
#include "assets/image.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "support/temp_dir.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/image_cache.hpp"
#include "ui/kit/image_cache_gpu.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/notes_panel.hpp"
#include "ui/workspace/result_card.hpp"
#include "ui/workspace/result_viewer.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <imgui.h>
#include <imgui_impl_wgpu.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::ui;
using namespace avgen::ui::workspace;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kW = 1100;
constexpr std::uint32_t kH = 760;

// Hills under a sky, light or dark.
void landscape(const fs::path& file, bool bright) {
    constexpr int w = 1280;
    constexpr int h = 720;
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(w) * h * 4, 255);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float v = static_cast<float>(y) / h;
            float c[3] = {bright ? 0.80f + 0.2f * v : 0.03f + 0.1f * v, bright ? 0.90f + 0.1f * v : 0.04f + 0.08f * v,
                          bright ? 1.0f : 0.12f + 0.1f * v};
            for (int k = 0; k < 4; ++k) {
                const float ridge = 0.45f + 0.13f * static_cast<float>(k) +
                                    0.05f * std::sin(static_cast<float>(x) * (0.004f + 0.002f * static_cast<float>(k)) + static_cast<float>(k) * 2.1f);
                if (v > ridge) {
                    const float s = bright ? 0.85f - 0.12f * static_cast<float>(k) : 0.10f - 0.02f * static_cast<float>(k);
                    c[0] = s * 0.8f;
                    c[1] = s;
                    c[2] = s * 0.85f;
                }
            }
            for (int k = 0; k < 3; ++k) {
                rgba[(static_cast<std::size_t>(y) * w + x) * 4 + k] = static_cast<std::uint8_t>(std::min(c[k], 1.0f) * 255.0f);
            }
        }
    }
    REQUIRE(assets::writePng(file, w, h, rgba).has_value());
}

} // namespace

TEST_CASE("Results: pictures of the Final and Preview labels", "[.final-label-look]") {
    const char* out = std::getenv("AVGEN_LOOK_DIR");
    REQUIRE(out != nullptr);
    fs::create_directories(out);
    const fs::path dir = testsupport::processTempDir() / "final_label_look";
    fs::create_directories(dir);
    landscape(dir / "bright.png", true);
    landscape(dir / "dark.png", false);
    auto gpuContext = gpu::Context::create(gpu::ContextDesc{});
    REQUIRE(gpuContext.has_value());
    gpu::Context& gpu = **gpuContext;
    wgpu::TextureDescriptor t{};
    t.size = {kW * 2, kH * 2, 1};
    t.format = wgpu::TextureFormat::RGBA8Unorm;
    t.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc;
    const wgpu::Texture picture = gpu.device().CreateTexture(&t);

    for (const bool light : {false, true}) {
        for (const bool labelled : {false, true}) {
            ImGuiContext* ctx = ImGui::CreateContext();
            testui::failOnImGuiErrors();
            ImGuiIO& io = ImGui::GetIO();
            io.DisplaySize = ImVec2(kW, kH);
            io.DisplayFramebufferScale = ImVec2(2.0f, 2.0f);
            io.IniFilename = nullptr;
            io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
            applyTheme(light ? app::AppearanceTheme::Light : app::AppearanceTheme::Dark);
            REQUIRE(kit::loadFonts());
            ImGui_ImplWGPU_InitInfo info;
            info.Device = gpu.device().Get();
            info.NumFramesInFlight = 1;
            info.RenderTargetFormat = WGPUTextureFormat_RGBA8Unorm;
            info.DepthStencilFormat = WGPUTextureFormat_Undefined;
            REQUIRE(ImGui_ImplWGPU_Init(&info));
            {
                kit::ImageCache cache(kit::makeGpuTextureSink(gpu));
                ResultViewer viewer;
                viewer.images = &cache;
                std::vector<ResultGroup> groups(1);
                const auto add = [&](const char* title, const char* file, bool final, std::vector<std::string> why) -> ResultCard& {
                    ResultCard c;
                    c.job = c.title = title;
                    c.image = (dir / file).string();
                    c.imageHash = file;
                    c.author = "Engine agent";
                    c.tier = "offline";
                    c.history = "seek";
                    if (labelled) {
                        c.isFinal = final;
                        c.previewReasons = std::move(why);
                    }
                    groups[0].cards.push_back(c);
                    return groups[0].cards.back();
                };
                add("valley dawn", "bright.png", false, {"mist not fully formed"});
                add("valley dawn full", "bright.png", true, {});
                add("valley night", "dark.png", false, {"lower quality", "small picture"}).older = true;
                add("valley night full", "dark.png", true, {});
                ResultCard& clip = add("night flight", "dark.png", false, {"Draft view"});
                clip.kind = ResultKind::Clip;
                clip.video = clip.image;
                add("from last month", "bright.png", false, {}).isFinal.reset();
                viewer.state().a = "valley dawn";
                viewer.state().b = "valley night full";
                viewer.state().mode = ViewMode::SideBySide;
                viewer.state().picked = true;
                for (int i = 0; i < 40; ++i) {
                    io.DeltaTime = 1.0f / 60.0f;
                    ImGui_ImplWGPU_NewFrame();
                    ImGui::NewFrame();
                    cache.pump();
                    ImGui::SetNextWindowPos(ImVec2(0, 0));
                    ImGui::SetNextWindowSize(ImVec2(kW, kH));
                    ImGui::Begin("results", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove);
                    viewer.drawControls(groups);
                    viewer.draw(groups, ImVec2(0.0f, 500.0f));
                    ResultCardEnv env;
                    env.images = &cache;
                    env.viewer = &viewer.state();
                    NotesController notes;
                    env.notes = &notes;
                    for (const ResultCard& c : groups[0].cards) {
                        ImGui::PushID(c.job.c_str());
                        drawResultCard(c, 170.0f, env);
                        ImGui::PopID();
                        ImGui::SameLine();
                    }
                    ImGui::End();
                    ImGui::Render();
                    (void)cache.waitIdle(std::chrono::milliseconds(2000));
                    wgpu::CommandEncoder encoder = gpu.device().CreateCommandEncoder();
                    wgpu::RenderPassColorAttachment color{};
                    color.view = picture.CreateView();
                    color.loadOp = wgpu::LoadOp::Clear;
                    color.storeOp = wgpu::StoreOp::Store;
                    wgpu::RenderPassDescriptor pass{};
                    pass.colorAttachmentCount = 1;
                    pass.colorAttachments = &color;
                    wgpu::RenderPassEncoder rp = encoder.BeginRenderPass(&pass);
                    ImGui_ImplWGPU_RenderDrawData(ImGui::GetDrawData(), rp.Get());
                    rp.End();
                    const wgpu::CommandBuffer commands = encoder.Finish();
                    gpu.queue().Submit(1, &commands);
                }
                const auto image = gpu::readTexture8(gpu, picture, kW * 2, kH * 2, false);
                REQUIRE(image.has_value());
                REQUIRE(assets::writePng(fs::path(out) / fmt::format("{}-{}.png", labelled ? "after" : "before", light ? "light" : "dark"),
                                         image->width, image->height, image->rgba)
                            .has_value());
            }
            ImGui_ImplWGPU_Shutdown();
            ImGui::DestroyContext(ctx);
        }
    }
}
