#include "rendering/contact_marks.hpp"

#include "gpu/context.hpp"
#include "gpu/frame_input_hash.hpp"
#include "gpu/frame_timeline.hpp"
#include "gpu/resource_stats.hpp"
#include "gpu/shader_library.hpp"

#include <algorithm>

namespace avgen::rendering {

namespace {

constexpr std::array<wgpu::TextureFormat, 2> kFormats{wgpu::TextureFormat::RGBA16Float, wgpu::TextureFormat::RGBA8Unorm};
constexpr std::array<std::uint32_t, 2> kTexelBytes{8, 4};

wgpu::Texture makeTexture(const wgpu::Device& device, std::uint32_t size, std::uint32_t layers, wgpu::TextureFormat format) {
    wgpu::TextureDescriptor d{};
    d.label = "contact-marks";
    d.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc;
    d.size = {size, size, layers};
    d.format = format;
    return device.CreateTexture(&d);
}

wgpu::TextureView viewOf(const wgpu::Texture& texture, wgpu::TextureViewDimension dimension, std::uint32_t layer, std::uint32_t count) {
    wgpu::TextureViewDescriptor d{};
    d.dimension = dimension;
    d.baseArrayLayer = layer;
    d.arrayLayerCount = count;
    d.mipLevelCount = 1;
    return texture.CreateView(&d);
}

} // namespace

Result<void> ContactMarksRenderer::init(gpu::Context& context, gpu::ShaderLibrary& shaders) {
    context_ = &context;
    const wgpu::Device& device = context.device();
    std::array<wgpu::BindGroupLayoutEntry, 2> entries{};
    entries[0].binding = 0;
    entries[0].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
    entries[0].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
    entries[1].binding = 1;
    entries[1].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
    entries[1].buffer.type = wgpu::BufferBindingType::Uniform;
    wgpu::BindGroupLayoutDescriptor ld{};
    ld.label = "contact-marks-group";
    ld.entryCount = entries.size();
    ld.entries = entries.data();
    layout_ = device.CreateBindGroupLayout(&ld);
    wgpu::PipelineLayoutDescriptor pd{};
    pd.label = "contact-marks-layout";
    pd.bindGroupLayoutCount = 1;
    pd.bindGroupLayouts = &layout_;
    pipelineLayout_ = device.CreatePipelineLayout(&pd);
    for (std::size_t i = 0; i < kFormats.size(); ++i) {
        placeholderTextures_[i] = makeTexture(device, 1, 1, kFormats[i]);
        placeholders_[i] = viewOf(placeholderTextures_[i], wgpu::TextureViewDimension::e2DArray, 0, 1);
    }
    return makePipeline(shaders);
}

Result<void> ContactMarksRenderer::reload(gpu::ShaderLibrary& shaders) { return makePipeline(shaders); }

Result<void> ContactMarksRenderer::makePipeline(gpu::ShaderLibrary& shaders) {
    auto module = shaders.load("contact_marks.wgsl");
    if (!module) {
        return std::unexpected(module.error());
    }
    wgpu::BlendState most{};
    most.color.operation = most.alpha.operation = wgpu::BlendOperation::Max;
    most.color.srcFactor = most.alpha.srcFactor = wgpu::BlendFactor::One;
    most.color.dstFactor = most.alpha.dstFactor = wgpu::BlendFactor::One;
    std::array<wgpu::ColorTargetState, 2> targets{};
    for (std::size_t i = 0; i < targets.size(); ++i) {
        targets[i].format = kFormats[i];
        targets[i].blend = &most;
    }
    wgpu::FragmentState fragment{};
    fragment.module = *module;
    fragment.entryPoint = "fs_mark";
    fragment.targetCount = targets.size();
    fragment.targets = targets.data();
    wgpu::RenderPipelineDescriptor d{};
    d.label = "contact-marks";
    d.layout = pipelineLayout_;
    d.vertex.module = *module;
    d.vertex.entryPoint = "vs_mark";
    d.primitive.topology = wgpu::PrimitiveTopology::TriangleStrip;
    d.fragment = &fragment;
    const wgpu::RenderPipeline made = gpu::createRenderPipeline(context_->device(), &d);
    if (!made) {
        return fail("the mark maps' pipeline could not be made");
    }
    pipeline_ = made;
    return {};
}

void ContactMarksRenderer::makeMaps(std::uint32_t storeys) {
    storeys_ = storeys;
    stats_.bytes = 0;
    const std::uint32_t layers = storeys * kMarkLevels;
    for (std::size_t i = 0; i < maps_.size(); ++i) {
        maps_[i].texture = makeTexture(context_->device(), kMarkMapSize, layers, kFormats[i]);
        maps_[i].view = viewOf(maps_[i].texture, wgpu::TextureViewDimension::e2DArray, 0, layers);
        for (std::uint32_t l = 0; l < layers; ++l) {
            maps_[i].layers[l] = viewOf(maps_[i].texture, wgpu::TextureViewDimension::e2D, l, 1);
        }
        stats_.bytes += static_cast<std::uint64_t>(kMarkMapSize) * kMarkMapSize * layers * kTexelBytes[i];
    }
}

void ContactMarksRenderer::update(std::span<const scene::ContactMark> marks, const glm::vec3& camera, const glm::vec3& target, float fovDegrees) {
    lane_ = bounds_ = glm::vec4(0.0f);
    stats_.marks = 0;
    if (marks.empty()) {
        return;
    }
    const glm::vec2 centre = markCentre(camera, target, fovDegrees);
    packMarks(marks, centre, camera.y, packed_);
    if (packed_.marks.empty()) {
        return;
    }
    const std::uint32_t storeys = packed_.counts[1] > 0 ? 2 : 1;
    if (storeys > storeys_) {
        makeMaps(storeys);
    }
    const wgpu::Device& device = context_->device();
    if (!levels_[0]) {
        for (std::uint32_t l = 0; l < kMarkLevels; ++l) {
            wgpu::BufferDescriptor bd{};
            bd.label = "contact-marks-level";
            bd.size = sizeof(glm::vec4);
            bd.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
            levels_[l] = device.CreateBuffer(&bd);
        }
    }
    for (std::uint32_t l = 0; l < kMarkLevels; ++l) {
        const glm::vec4 level(2.0f / markLevelMetres(l), markTexel(l), centre);
        gpu::writeBuffer(context_->queue(), levels_[l], 0, &level, sizeof(level));
    }
    const std::uint64_t bytes = packed_.marks.size() * sizeof(GpuMark);
    if (bytes > capacity_) {
        capacity_ = std::max<std::uint64_t>(bytes * 2, 16384);
        wgpu::BufferDescriptor bd{};
        bd.label = "contact-marks";
        bd.size = capacity_;
        bd.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        marks_ = device.CreateBuffer(&bd);
        for (std::uint32_t l = 0; l < kMarkLevels; ++l) {
            std::array<wgpu::BindGroupEntry, 2> entries{};
            entries[0].binding = 0;
            entries[0].buffer = marks_;
            entries[0].size = capacity_;
            entries[1].binding = 1;
            entries[1].buffer = levels_[l];
            entries[1].size = sizeof(glm::vec4);
            wgpu::BindGroupDescriptor gd{};
            gd.label = "contact-marks";
            gd.layout = layout_;
            gd.entryCount = entries.size();
            gd.entries = entries.data();
            groups_[l] = device.CreateBindGroup(&gd);
        }
    }
    gpu::writeBuffer(context_->queue(), marks_, 0, packed_.marks.data(), bytes);
    lane_ = glm::vec4(centre, 1.0f / kMarkMetres, static_cast<float>(storeys));
    bounds_ = glm::vec4(packed_.lo, packed_.hi);
    stats_.marks = static_cast<std::uint32_t>(packed_.marks.size());
}

void ContactMarksRenderer::encode(wgpu::CommandEncoder& encoder, gpu::FrameTimeline& timeline) {
    const auto storeys = static_cast<std::uint32_t>(lane_.w);
    for (std::uint32_t storey = 0; storey < storeys; ++storey) {
        for (std::uint32_t l = 0; l < kMarkLevels; ++l) {
            std::array<wgpu::RenderPassColorAttachment, 2> color{};
            for (std::size_t i = 0; i < color.size(); ++i) {
                color[i].view = maps_[i].layers[storey * kMarkLevels + l];
                color[i].loadOp = wgpu::LoadOp::Clear;
                color[i].storeOp = wgpu::StoreOp::Store;
            }
            color[0].clearValue = {0.0, 0.0, 0.0, -10000.0};
            wgpu::RenderPassDescriptor d{};
            d.label = "contact-marks";
            d.colorAttachmentCount = color.size();
            d.colorAttachments = color.data();
            d.timestampWrites = timeline.mark("contactmarks", gpu::FrameTimeline::PassKind::Render);
            wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&d);
            if (packed_.counts[storey] > 0) {
                pass.SetPipeline(pipeline_);
                pass.SetBindGroup(0, groups_[l]);
                pass.Draw(4, packed_.counts[storey], 0, storey == 0 ? 0 : packed_.counts[0]);
            }
            pass.End();
        }
    }
}

} // namespace avgen::rendering
