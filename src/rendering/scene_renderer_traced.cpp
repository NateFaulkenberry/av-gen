// Traced-opaque mode's resources (ADR-2254) and its refusal (ADR-2255). The passes themselves are encoded in
// SceneRenderer::render (scene_renderer.cpp), where the raster's own passes are, behind `traced` branches.

#include "rendering/scene_renderer.hpp"

#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_targets.hpp"

#include <fmt/format.h>

namespace avgen::rendering {

std::string SceneRenderer::tracedOpaqueRefusal() const {
    if (!offlineDeliverable_) {
        return "traced-opaque mode is offline only (ADR-2255): this renderer draws live or interactive output, which "
               "cannot wait seconds for a CPU path trace per frame, and a trace made for one frame would be shown "
               "against the next";
    }
    // ADR-2340: the Draft view (ADR-2200) draws stand-ins for the heavy features; a traced frame is the most expensive
    // picture there is, and composited under Draft's stand-ins it would be neither the Draft nor the deliverable.
    if (viewMode() != ViewMode::Full) {
        return fmt::format("traced-opaque mode needs the Full view (ADR-2340): this renderer is in the {} view, whose "
                           "stand-ins a traced frame would be composited under; switch the view to Full",
                           viewModeName(viewMode()));
    }
    return {};
}

Result<void> SceneRenderer::setTracedFrame(std::shared_ptr<const TracedFrame> frame) {
    if (frame == nullptr) {
        traced_.reset();
        return {};
    }
    if (const std::string why = tracedOpaqueRefusal(); !why.empty()) {
        return fail("{}", why);
    }
    if (!frame->valid()) {
        return fail("traced frame: its buffers do not match its {}x{} size", frame->width, frame->height);
    }
    if (!hdr_.valid() || frame->width != hdr_.width() || frame->height != hdr_.height()) {
        return fail("traced frame is {}x{} but the scene target is {}x{} (supersampling is not supported in "
                    "traced-opaque mode)",
                    frame->width, frame->height, hdr_.valid() ? hdr_.width() : 0u, hdr_.valid() ? hdr_.height() : 0u);
    }
    traced_ = std::move(frame);
    return {};
}

Result<void> SceneRenderer::ensureTracedResources(std::uint32_t width, std::uint32_t height) {
    const auto& device = context_.device();
    if (!tracedLayout_) {
        std::array<wgpu::BindGroupLayoutEntry, 4> entries{};
        for (std::uint32_t i = 0; i < entries.size(); ++i) {
            entries[i].binding = i;
            entries[i].visibility = wgpu::ShaderStage::Fragment;
            entries[i].texture.sampleType =
                i == 3 ? wgpu::TextureSampleType::Uint : wgpu::TextureSampleType::UnfilterableFloat;
            entries[i].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        }
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "traced-inject-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        tracedLayout_ = device.CreateBindGroupLayout(&desc);
    }
    if (!tracedDepthPipeline_ || !tracedColorPipeline_) {
        auto module = shaders_.load("traced_inject.wgsl");
        if (!module) return std::unexpected(module.error());
        const std::array<wgpu::BindGroupLayout, 2> layouts = {frameLayout_, tracedLayout_};
        wgpu::PipelineLayoutDescriptor layoutDesc{};
        layoutDesc.label = "traced-inject-pipeline-layout";
        layoutDesc.bindGroupLayoutCount = layouts.size();
        layoutDesc.bindGroupLayouts = layouts.data();
        const wgpu::PipelineLayout layout = device.CreatePipelineLayout(&layoutDesc);

        // The depth: written from frag_depth wherever the trace hit, over the prepass's clear.
        wgpu::DepthStencilState depthWrite{};
        depthWrite.format = kDepthFormat;
        depthWrite.depthWriteEnabled = wgpu::OptionalBool::True;
        depthWrite.depthCompare = wgpu::CompareFunction::Always;
        wgpu::FragmentState depthFragment{};
        depthFragment.module = *module;
        depthFragment.entryPoint = "fs_traced_depth";
        depthFragment.targetCount = 0;
        wgpu::RenderPipelineDescriptor d{};
        d.label = "traced-depth";
        d.layout = layout;
        d.vertex.module = *module;
        d.vertex.entryPoint = "vs_traced";
        d.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
        d.primitive.cullMode = wgpu::CullMode::None;
        d.depthStencil = &depthWrite;
        d.multisample.count = 1;
        d.multisample.mask = 0xFFFFFFFFu;
        d.fragment = &depthFragment;
        auto dp = finishPipeline(d, "traced-depth");
        if (!dp) return std::unexpected(dp.error());

        // The colour: the five scene targets, where the depth pass wrote (the same test, so the same pixels).
        std::array<wgpu::ColorTargetState, kSceneTargetCount> targets{};
        fillSceneTargets(targets, kHdrFormat, nullptr);
        wgpu::DepthStencilState depthRead{};
        depthRead.format = kDepthFormat;
        depthRead.depthWriteEnabled = wgpu::OptionalBool::False;
        depthRead.depthCompare = wgpu::CompareFunction::Always;
        wgpu::FragmentState colorFragment{};
        colorFragment.module = *module;
        colorFragment.entryPoint = "fs_traced_color";
        colorFragment.targetCount = kSceneTargetCount;
        colorFragment.targets = targets.data();
        wgpu::RenderPipelineDescriptor c = d;
        c.label = "traced-color";
        c.depthStencil = &depthRead;
        c.fragment = &colorFragment;
        auto cp = finishPipeline(c, "traced-color");
        if (!cp) return std::unexpected(cp.error());
        tracedDepthPipeline_ = *dp;
        tracedColorPipeline_ = *cp;
    }
    if (!tracedTextures_[0] || tracedTextures_[0].GetWidth() != width || tracedTextures_[0].GetHeight() != height) {
        const std::array<wgpu::TextureFormat, 4> formats = {
            wgpu::TextureFormat::RGBA32Float, wgpu::TextureFormat::RGBA32Float, wgpu::TextureFormat::RGBA32Float,
            wgpu::TextureFormat::R32Uint};
        const std::array<const char*, 4> labels = {"traced-radiance-depth", "traced-normal-roughness",
                                                   "traced-emission", "traced-ids"};
        std::array<wgpu::BindGroupEntry, 4> entries{};
        for (std::size_t i = 0; i < formats.size(); ++i) {
            wgpu::TextureDescriptor td{};
            td.label = labels[i];
            td.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
            td.dimension = wgpu::TextureDimension::e2D;
            td.size = {width, height, 1};
            td.format = formats[i];
            tracedTextures_[i] = device.CreateTexture(&td);
            entries[i].binding = static_cast<std::uint32_t>(i);
            entries[i].textureView = tracedTextures_[i].CreateView();
        }
        wgpu::BindGroupDescriptor gd{};
        gd.label = "traced-inject-group";
        gd.layout = tracedLayout_;
        gd.entryCount = entries.size();
        gd.entries = entries.data();
        tracedGroup_ = device.CreateBindGroup(&gd);
    }
    return {};
}

void SceneRenderer::uploadTracedFrame(const TracedFrame& frame) {
    const wgpu::Extent3D size = {frame.width, frame.height, 1};
    const auto write = [&](const wgpu::Texture& texture, const void* data, std::size_t texelBytes) {
        wgpu::TexelCopyTextureInfo destination{};
        destination.texture = texture;
        wgpu::TexelCopyBufferLayout layout{};
        layout.bytesPerRow = static_cast<std::uint32_t>(frame.width * texelBytes);
        layout.rowsPerImage = frame.height;
        context_.queue().WriteTexture(&destination, data, frame.pixels() * texelBytes, &layout, &size);
    };
    write(tracedTextures_[0], frame.radianceDepth.data(), sizeof(glm::vec4));
    write(tracedTextures_[1], frame.normalRoughness.data(), sizeof(glm::vec4));
    write(tracedTextures_[2], frame.emission.data(), sizeof(glm::vec4));
    write(tracedTextures_[3], frame.ids.data(), sizeof(std::uint32_t));
}

} // namespace avgen::rendering
