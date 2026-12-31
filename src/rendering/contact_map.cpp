#include "rendering/contact_map.hpp"

#include "gpu/context.hpp"
#include "gpu/frame_input_hash.hpp"
#include "gpu/frame_timeline.hpp"
#include "gpu/shader_library.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace avgen::rendering {

namespace {

constexpr wgpu::TextureFormat kFormat = wgpu::TextureFormat::RGBA16Float;
constexpr std::uint64_t kUniformBytes = 16;

wgpu::Texture makeTexture(const wgpu::Device& device, std::uint32_t size, const char* label) {
    wgpu::TextureDescriptor d{};
    d.label = label;
    d.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc;
    d.dimension = wgpu::TextureDimension::e2D;
    d.size = {size, size, 2};
    d.format = kFormat;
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

Result<void> ContactMap::init(gpu::Context& context, gpu::ShaderLibrary& shaders) {
    context_ = &context;
    const wgpu::Device& device = context.device();
    std::array<wgpu::BindGroupLayoutEntry, 2> entries{};
    entries[0].binding = 0;
    entries[0].visibility = wgpu::ShaderStage::Vertex;
    entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
    entries[0].buffer.minBindingSize = kUniformBytes;
    entries[1].binding = 1;
    entries[1].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
    entries[1].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
    wgpu::BindGroupLayoutDescriptor gd{};
    gd.label = "contact-map-group";
    gd.entryCount = entries.size();
    gd.entries = entries.data();
    groupLayout_ = device.CreateBindGroupLayout(&gd);
    wgpu::PipelineLayoutDescriptor pd{};
    pd.label = "contact-map-layout";
    pd.bindGroupLayoutCount = 1;
    pd.bindGroupLayouts = &groupLayout_;
    layout_ = device.CreatePipelineLayout(&pd);
    wgpu::SamplerDescriptor sd{};
    sd.label = "contact-map-sampler";
    sd.addressModeU = sd.addressModeV = wgpu::AddressMode::ClampToEdge;
    sd.magFilter = sd.minFilter = wgpu::FilterMode::Linear;
    sampler_ = device.CreateSampler(&sd);
    placeholderTexture_ = makeTexture(device, 1, "contact-map-placeholder");
    placeholder_ = viewOf(placeholderTexture_, wgpu::TextureViewDimension::e2DArray, 0, 2);
    return reload(shaders);
}

Result<void> ContactMap::reload(gpu::ShaderLibrary& shaders) {
    auto module = shaders.load("contact_map.wgsl");
    if (!module) {
        return std::unexpected(module.error());
    }
    // The largest of each amount, whatever the order.
    wgpu::BlendState most{};
    most.color.operation = most.alpha.operation = wgpu::BlendOperation::Max;
    most.color.srcFactor = most.alpha.srcFactor = wgpu::BlendFactor::One;
    most.color.dstFactor = most.alpha.dstFactor = wgpu::BlendFactor::One;
    wgpu::ColorTargetState target{};
    target.format = kFormat;
    target.blend = &most;
    wgpu::FragmentState fragment{};
    fragment.module = *module;
    fragment.entryPoint = "fs_press";
    fragment.targetCount = 1;
    fragment.targets = &target;
    wgpu::RenderPipelineDescriptor d{};
    d.label = "contact-map";
    d.layout = layout_;
    d.vertex.module = *module;
    d.vertex.entryPoint = "vs_press";
    d.primitive.topology = wgpu::PrimitiveTopology::TriangleStrip;
    d.fragment = &fragment;
    pipeline_ = context_->device().CreateRenderPipeline(&d);
    return pipeline_ ? Result<void>{} : Result<void>(fail("the contact map's pipeline could not be made"));
}

void ContactMap::update(const scene::Scene::Presses& presses, const glm::vec3& camera) {
    lane_ = glm::vec4(0.0f);
    bounds_ = glm::vec4(0.0f);
    counts_[0] = counts_[1] = 0;
    stats_.presses = 0;
    if (!presses.any()) {
        return;
    }
    const glm::vec2 centre = contactMapCentre(camera);
    staging_.clear();
    glm::vec2 lo(1.0e9f);
    glm::vec2 hi(-1.0e9f);
    for (int layer = 0; layer < 2; ++layer) {
        contactMapPresses(layer == 0 ? presses.now : presses.before, camera, near_);
        for (const contact::Press& p : near_) {
            staging_.push_back(
                {.at = p.at, .along = p.along, .radius = p.radius, .amount = p.amount, .unused = {}});
            lo = glm::min(lo, p.at - p.radius - kContactMapTexel); // the filter spreads a press by a texel
            hi = glm::max(hi, p.at + p.radius + kContactMapTexel);
        }
        counts_[layer] = static_cast<std::uint32_t>(near_.size());
    }
    if (staging_.empty()) {
        return;
    }
    const wgpu::Device& device = context_->device();
    if (!texture_) {
        texture_ = makeTexture(device, kContactMapSize, "contact-map");
        view_ = viewOf(texture_, wgpu::TextureViewDimension::e2DArray, 0, 2);
        layers_[0] = viewOf(texture_, wgpu::TextureViewDimension::e2D, 0, 1);
        layers_[1] = viewOf(texture_, wgpu::TextureViewDimension::e2D, 1, 1);
        wgpu::BufferDescriptor bd{};
        bd.label = "contact-map-view";
        bd.size = kUniformBytes;
        bd.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        uniform_ = device.CreateBuffer(&bd);
        stats_.bytes = static_cast<std::uint64_t>(kContactMapSize) * kContactMapSize * 2 * 8;
    }
    const std::uint64_t bytes = staging_.size() * sizeof(Gpu);
    if (bytes > capacity_) {
        capacity_ = std::max<std::uint64_t>(bytes * 2, 256 * sizeof(Gpu));
        wgpu::BufferDescriptor bd{};
        bd.label = "contact-map-presses";
        bd.size = capacity_;
        bd.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        buffer_ = device.CreateBuffer(&bd);
        std::array<wgpu::BindGroupEntry, 2> entries{};
        entries[0].binding = 0;
        entries[0].buffer = uniform_;
        entries[0].size = kUniformBytes;
        entries[1].binding = 1;
        entries[1].buffer = buffer_;
        entries[1].size = capacity_;
        wgpu::BindGroupDescriptor gd{};
        gd.label = "contact-map-group";
        gd.layout = groupLayout_;
        gd.entryCount = entries.size();
        gd.entries = entries.data();
        group_ = device.CreateBindGroup(&gd);
    }
    const glm::vec4 view(centre, 2.0f / kContactMapMetres, 0.0f);
    gpu::writeBuffer(context_->queue(), uniform_, 0, &view, sizeof(view));
    gpu::writeBuffer(context_->queue(), buffer_, 0, staging_.data(), bytes);
    bounds_ = glm::vec4(lo, hi);
    lane_ = glm::vec4(centre, 1.0f / kContactMapMetres, 1.0f);
    stats_.presses = static_cast<std::uint32_t>(staging_.size());
}

void ContactMap::encode(wgpu::CommandEncoder& encoder, gpu::FrameTimeline& timeline) {
    if (lane_.w <= 0.0f) {
        return;
    }
    for (std::uint32_t layer = 0; layer < 2; ++layer) {
        wgpu::RenderPassColorAttachment color{};
        color.view = layers_[layer];
        color.loadOp = wgpu::LoadOp::Clear;
        color.storeOp = wgpu::StoreOp::Store;
        color.clearValue = {0.0, 0.0, 0.0, 0.0};
        wgpu::RenderPassDescriptor d{};
        d.label = "contact-map";
        d.colorAttachmentCount = 1;
        d.colorAttachments = &color;
        d.timestampWrites = timeline.mark("contactmap", gpu::FrameTimeline::PassKind::Render);
        wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&d);
        if (counts_[layer] > 0) {
            pass.SetPipeline(pipeline_);
            pass.SetBindGroup(0, group_);
            pass.Draw(4, counts_[layer], 0, layer == 0 ? 0 : counts_[0]);
        }
        pass.End();
    }
}

} // namespace avgen::rendering
