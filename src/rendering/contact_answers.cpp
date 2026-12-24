#include "rendering/contact_answers.hpp"

#include "gpu/context.hpp"
#include "gpu/frame_input_hash.hpp"
#include "gpu/frame_timeline.hpp"
#include "gpu/resource_stats.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/contact_map_view.hpp"
#include "rendering/scene_targets.hpp"

#include <algorithm>
#include <array>

namespace avgen::rendering {

namespace {

constexpr wgpu::TextureFormat kFormat = wgpu::TextureFormat::RGBA16Float;
// Layer 0 is a quarter as wide as the contact map and four times as fine; layer 1 is as wide. common.wgsl has the 4.
constexpr float kLayerMetres[2] = {kContactMapMetres / 4.0f, kContactMapMetres};
constexpr std::uint32_t kSize = kContactMapSize;
constexpr std::uint32_t kPerBurst = 256; // shaders/contact_burst.wgsl
constexpr float kBurstsWithin = 120.0f;  // metres; a speck is far under a pixel by then

wgpu::BindGroupLayout storageLayout(const wgpu::Device& device, const char* label) {
    wgpu::BindGroupLayoutEntry entry{};
    entry.binding = 0;
    entry.visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
    entry.buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
    wgpu::BindGroupLayoutDescriptor d{};
    d.label = label;
    d.entryCount = 1;
    d.entries = &entry;
    return device.CreateBindGroupLayout(&d);
}

wgpu::Texture makeTexture(const wgpu::Device& device, std::uint32_t size, const char* label) {
    wgpu::TextureDescriptor d{};
    d.label = label;
    d.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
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

Result<void> ContactAnswersRenderer::initMap(gpu::Context& context, gpu::ShaderLibrary& shaders) {
    context_ = &context;
    const wgpu::Device& device = context.device();
    glowLayout_ = storageLayout(device, "contact-glow-group");
    wgpu::PipelineLayoutDescriptor pd{};
    pd.label = "contact-glow-layout";
    pd.bindGroupLayoutCount = 1;
    pd.bindGroupLayouts = &glowLayout_;
    glowPipelineLayout_ = device.CreatePipelineLayout(&pd);
    wgpu::BufferDescriptor bd{};
    bd.label = "contact-ripples";
    bd.size = kRipplesBytes;
    bd.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
    ripples_ = device.CreateBuffer(&bd);
    placeholderTexture_ = makeTexture(device, 1, "contact-glow-placeholder");
    placeholder_ = viewOf(placeholderTexture_, wgpu::TextureViewDimension::e2DArray, 0, 2);
    return makeMapPipeline(shaders);
}

Result<void> ContactAnswersRenderer::initBursts(gpu::ShaderLibrary& shaders, wgpu::TextureFormat hdrFormat, wgpu::TextureFormat depthFormat,
                                                const wgpu::BindGroupLayout& frameLayout) {
    hdrFormat_ = hdrFormat;
    depthFormat_ = depthFormat;
    const wgpu::Device& device = context_->device();
    burstLayout_ = storageLayout(device, "contact-burst-group");
    const std::array<wgpu::BindGroupLayout, 2> groups{frameLayout, burstLayout_};
    wgpu::PipelineLayoutDescriptor pd{};
    pd.label = "contact-burst-layout";
    pd.bindGroupLayoutCount = groups.size();
    pd.bindGroupLayouts = groups.data();
    burstPipelineLayout_ = device.CreatePipelineLayout(&pd);
    return makeBurstPipeline(shaders);
}

Result<void> ContactAnswersRenderer::reload(gpu::ShaderLibrary& shaders) {
    if (auto r = makeMapPipeline(shaders); !r) {
        return r;
    }
    return burstPipelineLayout_ ? makeBurstPipeline(shaders) : Result<void>{};
}

Result<void> ContactAnswersRenderer::makeMapPipeline(gpu::ShaderLibrary& shaders) {
    auto module = shaders.load("contact_glow.wgsl");
    if (!module) {
        return std::unexpected(module.error());
    }
    wgpu::BlendState most{};
    most.color.operation = most.alpha.operation = wgpu::BlendOperation::Max;
    most.color.srcFactor = most.alpha.srcFactor = wgpu::BlendFactor::One;
    most.color.dstFactor = most.alpha.dstFactor = wgpu::BlendFactor::One;
    wgpu::ColorTargetState target{};
    target.format = kFormat;
    target.blend = &most;
    wgpu::FragmentState fragment{};
    fragment.module = *module;
    fragment.entryPoint = "fs_glow";
    fragment.targetCount = 1;
    fragment.targets = &target;
    wgpu::RenderPipelineDescriptor d{};
    d.label = "contact-glow";
    d.layout = glowPipelineLayout_;
    d.vertex.module = *module;
    d.vertex.entryPoint = "vs_glow";
    d.primitive.topology = wgpu::PrimitiveTopology::TriangleStrip;
    d.fragment = &fragment;
    const wgpu::RenderPipeline made = gpu::createRenderPipeline(context_->device(), &d);
    if (!made) {
        return fail("the glow map's pipeline could not be made");
    }
    glowPipeline_ = made;
    return {};
}

Result<void> ContactAnswersRenderer::makeBurstPipeline(gpu::ShaderLibrary& shaders) {
    auto module = shaders.load("contact_burst.wgsl");
    if (!module) {
        return std::unexpected(module.error());
    }
    wgpu::BlendState over{}; // colour times coverage, over what is there
    over.color.operation = over.alpha.operation = wgpu::BlendOperation::Add;
    over.color.srcFactor = over.alpha.srcFactor = wgpu::BlendFactor::One;
    over.color.dstFactor = over.alpha.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
    wgpu::BlendState emission = over;
    emission.alpha.operation = wgpu::BlendOperation::Max;
    emission.alpha.dstFactor = wgpu::BlendFactor::One;
    wgpu::BlendState velocity = over; // by coverage, as a ribbon's
    velocity.color.srcFactor = wgpu::BlendFactor::SrcAlpha;
    velocity.alpha.dstFactor = wgpu::BlendFactor::Zero;
    const auto formats = sceneTargetFormats(hdrFormat_);
    std::array<wgpu::ColorTargetState, kSceneTargetCount> targets{};
    for (std::uint32_t i = 0; i < kSceneTargetCount; ++i) {
        targets[i].format = formats[i];
        targets[i].writeMask = (i == 1 || i == 4) ? wgpu::ColorWriteMask::None : wgpu::ColorWriteMask::All;
    }
    targets[0].blend = &over;
    targets[2].blend = &velocity;
    targets[3].blend = &emission;
    wgpu::FragmentState fragment{};
    fragment.module = *module;
    fragment.entryPoint = "fs_speck";
    fragment.targetCount = kSceneTargetCount;
    fragment.targets = targets.data();
    wgpu::DepthStencilState depth{};
    depth.format = depthFormat_;
    depth.depthWriteEnabled = wgpu::OptionalBool::False;
    depth.depthCompare = wgpu::CompareFunction::Less;
    wgpu::RenderPipelineDescriptor d{};
    d.label = "contact-burst";
    d.layout = burstPipelineLayout_;
    d.vertex.module = *module;
    d.vertex.entryPoint = "vs_speck";
    d.primitive.topology = wgpu::PrimitiveTopology::TriangleStrip;
    d.depthStencil = &depth;
    d.fragment = &fragment;
    const wgpu::RenderPipeline made = gpu::createRenderPipeline(context_->device(), &d);
    if (!made) {
        return fail("the contact burst's pipeline could not be made");
    }
    burstPipeline_ = made;
    return {};
}

void ContactAnswersRenderer::write(Array& array, const wgpu::BindGroupLayout& layout, const void* data, std::uint64_t bytes,
                                   const char* label) {
    if (bytes > array.capacity) {
        array.capacity = std::max<std::uint64_t>(bytes * 2, 8192);
        wgpu::BufferDescriptor bd{};
        bd.label = label;
        bd.size = array.capacity;
        bd.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        array.buffer = context_->device().CreateBuffer(&bd);
        wgpu::BindGroupEntry entry{};
        entry.binding = 0;
        entry.buffer = array.buffer;
        entry.size = array.capacity;
        wgpu::BindGroupDescriptor gd{};
        gd.label = label;
        gd.layout = layout;
        gd.entryCount = 1;
        gd.entries = &entry;
        array.group = context_->device().CreateBindGroup(&gd);
    }
    gpu::writeBuffer(context_->queue(), array.buffer, 0, data, bytes);
}

void ContactAnswersRenderer::update(const scene::ContactAnswers& answers, const glm::vec3& camera) {
    const auto ripples = std::min<std::uint32_t>(static_cast<std::uint32_t>(answers.ripples.size()), kMostRipples);
    if (ripples > 0 || stats_.ripples > 0) {
        std::array<glm::vec4, 1 + 2 * kMostRipples> data{};
        data[0].x = static_cast<float>(ripples);
        for (std::uint32_t i = 0; i < ripples; ++i) {
            const scene::WaterContact& r = answers.ripples[i];
            data[1 + 2 * i] = glm::vec4(r.position, r.radius);
            data[2 + 2 * i] = glm::vec4(r.age, r.life, r.strength, 0.0f);
        }
        static_assert(sizeof(data) == kRipplesBytes);
        gpu::writeBuffer(context_->queue(), ripples_, 0, data.data(), sizeof(data));
    }
    stats_.ripples = ripples;
    const std::vector<scene::ContactGlow>& glows = answers.glows;
    lane_ = bounds_ = glm::vec4(0.0f);
    layerCounts_[0] = layerCounts_[1] = 0;
    stats_.glows = 0;
    if (glows.empty()) {
        return;
    }
    const glm::vec2 centre = contactMapCentre(camera); // on whole texels of both layers
    glows_.clear();
    glm::vec2 lo(1.0e9f), hi(-1.0e9f);
    for (int layer = 0; layer < 2; ++layer) {
        const float half = 0.5f * kLayerMetres[layer];
        const std::size_t first = glows_.size();
        for (const scene::ContactGlow& g : glows) {
            const glm::vec2 at = glm::vec2(g.at.x, g.at.z) - centre;
            const float away = glm::length(glm::vec2(g.at.x - camera.x, g.at.z - camera.z));
            const float near = 1.0f - glm::smoothstep(kContactMapFadeFrom, kContactMapFadeTo, away);
            if (near <= 0.0f || std::max(std::abs(at.x), std::abs(at.y)) > half + g.radius) {
                continue;
            }
            glows_.push_back({glm::vec3(at.x, g.at.y - camera.y, at.y), g.radius, g.radiance * near, 1.0f / half});
            const glm::vec2 pad(g.radius + kContactMapTexel);
            lo = glm::min(lo, at + centre - pad);
            hi = glm::max(hi, at + centre + pad);
        }
        layerCounts_[layer] = static_cast<std::uint32_t>(glows_.size() - first);
    }
    if (glows_.empty()) {
        return;
    }
    if (!texture_) {
        texture_ = makeTexture(context_->device(), kSize, "contact-glow");
        view_ = viewOf(texture_, wgpu::TextureViewDimension::e2DArray, 0, 2);
        layers_[0] = viewOf(texture_, wgpu::TextureViewDimension::e2D, 0, 1);
        layers_[1] = viewOf(texture_, wgpu::TextureViewDimension::e2D, 1, 1);
        stats_.bytes = static_cast<std::uint64_t>(kSize) * kSize * 2 * 8;
    }
    write(glowArray_, glowLayout_, glows_.data(), glows_.size() * sizeof(GpuGlow), "contact-glows");
    bounds_ = glm::vec4(lo, hi);
    lane_ = glm::vec4(centre, 1.0f / kContactMapMetres, 1.0f);
    stats_.glows = layerCounts_[1];
}

void ContactAnswersRenderer::encode(wgpu::CommandEncoder& encoder, gpu::FrameTimeline& timeline) {
    if (lane_.w <= 0.0f) {
        return;
    }
    for (std::uint32_t layer = 0; layer < 2; ++layer) {
        wgpu::RenderPassColorAttachment color{};
        color.view = layers_[layer];
        color.loadOp = wgpu::LoadOp::Clear;
        color.storeOp = wgpu::StoreOp::Store;
        color.clearValue = {0.0, 0.0, 0.0, -10000.0};
        wgpu::RenderPassDescriptor d{};
        d.label = "contact-glow";
        d.colorAttachmentCount = 1;
        d.colorAttachments = &color;
        d.timestampWrites = timeline.mark("contactglow", gpu::FrameTimeline::PassKind::Render);
        wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&d);
        if (layerCounts_[layer] > 0) {
            pass.SetPipeline(glowPipeline_);
            pass.SetBindGroup(0, glowArray_.group);
            pass.Draw(4, layerCounts_[layer], 0, layer == 0 ? 0 : layerCounts_[0]);
        }
        pass.End();
    }
}

bool ContactAnswersRenderer::draw(wgpu::RenderPassEncoder& pass, const wgpu::BindGroup& frameGroup,
                                  const std::vector<scene::ContactBurst>& bursts, const glm::vec3& camera, float step) {
    stats_.bursts = stats_.specks = 0;
    if (bursts.empty() || !burstPipeline_) {
        return false;
    }
    bursts_.clear();
    counts_.clear();
    for (const scene::ContactBurst& b : bursts) {
        if (glm::distance(b.at, camera) > kBurstsWithin || b.count < 1.0f) {
            continue;
        }
        GpuBurst g{};
        g.at = b.at;
        g.age = b.age;
        g.normal = b.normal;
        g.ageBefore = std::max(b.age - step, 0.0f);
        g.along = b.along;
        g.life = b.life;
        g.color = b.color;
        g.glow = b.glow;
        g.size = b.size;
        g.speed = b.speed;
        g.spread = b.spread;
        g.fall = b.fall;
        g.seed = b.seed;
        g.wide = b.wide;
        g.lies = b.lies ? 1u : 0u;
        bursts_.push_back(g);
        counts_.push_back(std::min(static_cast<std::uint32_t>(b.count), kPerBurst));
    }
    if (bursts_.empty()) {
        return false;
    }
    write(burstArray_, burstLayout_, bursts_.data(), bursts_.size() * sizeof(GpuBurst), "contact-bursts");
    pass.SetPipeline(burstPipeline_);
    pass.SetBindGroup(0, frameGroup);
    pass.SetBindGroup(1, burstArray_.group);
    for (std::uint32_t i = 0; i < counts_.size(); ++i) {
        pass.Draw(4, counts_[i], 0, i * kPerBurst);
        stats_.specks += counts_[i];
    }
    stats_.bursts = static_cast<std::uint32_t>(counts_.size());
    return true;
}

} // namespace avgen::rendering
