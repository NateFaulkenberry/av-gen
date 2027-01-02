#pragma once

// For the hidden "look" cases: the current ImGui context's frames drawn into a texture and saved as a PNG. No window.

#include "assets/image.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "ui/theme.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_impl_wgpu.h>

#include <filesystem>
#include <memory>

namespace testui {

class Picture {
public:
    // `io.DisplaySize` is set; the picture is twice that, as on a Retina screen.
    void open(bool light) {
        avgen::ui::applyTheme(light ? avgen::app::AppearanceTheme::Light : avgen::app::AppearanceTheme::Dark);
        ImGuiIO& io = ImGui::GetIO();
        io.DisplayFramebufferScale = ImVec2(2.0f, 2.0f);
        auto made = avgen::gpu::Context::create(avgen::gpu::ContextDesc{});
        REQUIRE(made.has_value());
        gpu_ = std::move(*made);
        ImGui_ImplWGPU_InitInfo info;
        info.Device = gpu_->device().Get();
        info.NumFramesInFlight = 1;
        info.RenderTargetFormat = WGPUTextureFormat_RGBA8Unorm;
        info.DepthStencilFormat = WGPUTextureFormat_Undefined;
        REQUIRE(ImGui_ImplWGPU_Init(&info));
        // Frames already made without a device gave the textures a stand-in id: they are made again, for real.
        for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
            if (t->Status == ImTextureStatus_OK) {
                t->SetTexID(ImTextureID_Invalid);
                t->SetStatus(ImTextureStatus_WantCreate);
            }
        }
        width_ = static_cast<std::uint32_t>(io.DisplaySize.x * 2.0f);
        height_ = static_cast<std::uint32_t>(io.DisplaySize.y * 2.0f);
        wgpu::TextureDescriptor t{};
        t.size = {width_, height_, 1};
        t.format = wgpu::TextureFormat::RGBA8Unorm;
        t.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc;
        texture_ = gpu_->device().CreateTexture(&t);
    }
    [[nodiscard]] bool isOpen() const { return gpu_ != nullptr; }
    // For a case whose pictures need real textures (the image cache's sink).
    [[nodiscard]] avgen::gpu::Context& context() { return *gpu_; }
    // Before the context is destroyed.
    void close() {
        if (gpu_) {
            ImGui_ImplWGPU_Shutdown();
            texture_ = nullptr;
            gpu_.reset();
        }
    }
    void newFrame() {
        if (gpu_) {
            ImGui_ImplWGPU_NewFrame();
        }
    }
    void draw() {
        wgpu::CommandEncoder encoder = gpu_->device().CreateCommandEncoder();
        wgpu::RenderPassColorAttachment color{};
        color.view = texture_.CreateView();
        color.loadOp = wgpu::LoadOp::Clear;
        color.storeOp = wgpu::StoreOp::Store;
        color.clearValue = {0.0, 0.0, 0.0, 1.0};
        wgpu::RenderPassDescriptor pass{};
        pass.colorAttachmentCount = 1;
        pass.colorAttachments = &color;
        wgpu::RenderPassEncoder rp = encoder.BeginRenderPass(&pass);
        ImGui_ImplWGPU_RenderDrawData(ImGui::GetDrawData(), rp.Get());
        rp.End();
        const wgpu::CommandBuffer commands = encoder.Finish();
        gpu_->queue().Submit(1, &commands);
    }
    auto pixels() {
        auto image = avgen::gpu::readTexture8(*gpu_, texture_, width_, height_, false);
        REQUIRE(image.has_value());
        return std::move(*image);
    }
    void save(const std::filesystem::path& file) {
        std::filesystem::create_directories(file.parent_path());
        const auto image = pixels();
        REQUIRE(avgen::assets::writePng(file, image.width, image.height, image.rgba).has_value());
    }

private:
    std::unique_ptr<avgen::gpu::Context> gpu_;
    wgpu::Texture texture_;
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
};

} // namespace testui
