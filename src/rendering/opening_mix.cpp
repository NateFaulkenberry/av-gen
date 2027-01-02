#include "rendering/opening_mix.hpp"

#include "gpu/context.hpp"
#include "gpu/frame_input_hash.hpp"
#include "gpu/resource_stats.hpp"
#include "gpu/shader_library.hpp"

#include <algorithm>
#include <array>

namespace avgen::rendering {

namespace {
constexpr wgpu::TextureFormat kFormat = wgpu::TextureFormat::BGRA8Unorm;

struct Uniforms {
    std::array<std::int32_t, 4> box{};
    std::array<float, 4> shown{};
};
} // namespace

Result<void> OpeningMix::build() {
    if (pipeline_) {
        return {};
    }
    auto module = shaders_.load("opening_mix.wgsl");
    if (!module) {
        return std::unexpected(module.error());
    }
    const wgpu::Device& device = context_.device();
    std::array<wgpu::BindGroupLayoutEntry, 3> entries{};
    for (std::uint32_t i = 0; i < 3; ++i) {
        entries[i].binding = i;
        entries[i].visibility = wgpu::ShaderStage::Fragment;
    }
    entries[0].texture.sampleType = entries[1].texture.sampleType = wgpu::TextureSampleType::UnfilterableFloat;
    entries[0].texture.viewDimension = entries[1].texture.viewDimension = wgpu::TextureViewDimension::e2D;
    entries[2].buffer.type = wgpu::BufferBindingType::Uniform;
    entries[2].buffer.minBindingSize = sizeof(Uniforms);
    wgpu::BindGroupLayoutDescriptor layout{};
    layout.label = "opening-mix-layout";
    layout.entryCount = entries.size();
    layout.entries = entries.data();
    layout_ = device.CreateBindGroupLayout(&layout);
    wgpu::PipelineLayoutDescriptor pipelineLayout{};
    pipelineLayout.label = "opening-mix-pipeline-layout";
    pipelineLayout.bindGroupLayoutCount = 1;
    pipelineLayout.bindGroupLayouts = &layout_;

    wgpu::ColorTargetState target{};
    target.format = kFormat;
    wgpu::FragmentState fragment{};
    fragment.module = *module;
    fragment.entryPoint = "fs_main";
    fragment.targetCount = 1;
    fragment.targets = &target;
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = "opening-mix";
    desc.layout = device.CreatePipelineLayout(&pipelineLayout);
    desc.vertex.module = *module;
    desc.vertex.entryPoint = "vs_main";
    desc.fragment = &fragment;
    pipeline_ = gpu::createRenderPipeline(device, &desc);
    if (!pipeline_) {
        return fail("the opening's pipeline could not be made");
    }
    wgpu::BufferDescriptor buffer{};
    buffer.label = "opening-mix-uniforms";
    buffer.size = sizeof(Uniforms);
    buffer.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
    uniforms_ = device.CreateBuffer(&buffer);
    return {};
}

Result<void> OpeningMix::resize(std::uint32_t width, std::uint32_t height) {
    if (picture_ && picture_.GetWidth() == width && picture_.GetHeight() == height) {
        return {};
    }
    art_.emplace(static_cast<int>(width), static_cast<int>(height));
    const core::OpeningArt::Box& box = art_->box();
    const auto boxWidth = static_cast<std::uint32_t>(std::max(box.width, 1));
    const auto boxHeight = static_cast<std::uint32_t>(std::max(box.height, 1));
    pixels_.assign(static_cast<std::size_t>(boxWidth) * boxHeight, 0);
    wgpu::TextureDescriptor desc{};
    desc.label = "opening-mix-picture";
    desc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc;
    desc.size = {width, height, 1};
    desc.format = kFormat;
    picture_ = context_.device().CreateTexture(&desc);
    desc.label = "opening-mix-logo";
    desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
    desc.size = {boxWidth, boxHeight, 1};
    logo_ = context_.device().CreateTexture(&desc);
    return picture_ && logo_ ? Result<void>{} : fail("the opening's {}x{} picture could not be made", width, height);
}

Result<wgpu::Texture> OpeningMix::draw(const wgpu::Texture& scene, const Moment& moment) {
    if (!scene || scene.GetFormat() != kFormat) {
        return fail("the opening mixes into a BGRA8 picture only");
    }
    if (auto r = build(); !r) {
        return std::unexpected(r.error());
    }
    if (auto r = resize(scene.GetWidth(), scene.GetHeight()); !r) {
        return std::unexpected(r.error());
    }
    Uniforms uniforms;
    uniforms.shown[0] = static_cast<float>(moment.shown);
    const core::OpeningArt::Box& box = art_->box();
    if (moment.keep > 0.0 && box.width > 0) {
        art_->draw(moment.seconds, moment.keep, pixels_.data(), box.width);
        uniforms.box = {box.x, box.y, box.width, box.height};
        wgpu::TexelCopyTextureInfo to{};
        to.texture = logo_;
        wgpu::TexelCopyBufferLayout layout{};
        layout.bytesPerRow = static_cast<std::uint32_t>(box.width) * 4;
        layout.rowsPerImage = static_cast<std::uint32_t>(box.height);
        const wgpu::Extent3D size{static_cast<std::uint32_t>(box.width), static_cast<std::uint32_t>(box.height), 1};
        context_.queue().WriteTexture(&to, pixels_.data(), pixels_.size() * 4, &layout, &size);
    }
    gpu::writeBuffer(context_.queue(), uniforms_, 0, &uniforms, sizeof(uniforms));

    std::array<wgpu::BindGroupEntry, 3> entries{};
    entries[0].binding = 0;
    entries[0].textureView = scene.CreateView();
    entries[1].binding = 1;
    entries[1].textureView = logo_.CreateView();
    entries[2].binding = 2;
    entries[2].buffer = uniforms_;
    entries[2].size = sizeof(Uniforms);
    wgpu::BindGroupDescriptor group{};
    group.label = "opening-mix-group";
    group.layout = layout_;
    group.entryCount = entries.size();
    group.entries = entries.data();
    const wgpu::BindGroup bound = context_.device().CreateBindGroup(&group);

    wgpu::RenderPassColorAttachment colour{};
    colour.view = picture_.CreateView();
    colour.loadOp = wgpu::LoadOp::Clear;
    colour.storeOp = wgpu::StoreOp::Store;
    wgpu::RenderPassDescriptor pass{};
    pass.label = "opening-mix";
    pass.colorAttachmentCount = 1;
    pass.colorAttachments = &colour;
    const wgpu::CommandEncoder encoder = context_.device().CreateCommandEncoder();
    const wgpu::RenderPassEncoder draw = encoder.BeginRenderPass(&pass);
    draw.SetPipeline(pipeline_);
    draw.SetBindGroup(0, bound);
    draw.Draw(3);
    draw.End();
    const wgpu::CommandBuffer commands = encoder.Finish();
    context_.queue().Submit(1, &commands);
    return picture_;
}

} // namespace avgen::rendering
