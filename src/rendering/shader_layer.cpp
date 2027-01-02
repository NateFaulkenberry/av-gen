#include "rendering/shader_layer.hpp"
#include "gpu/resource_stats.hpp"
#include "gpu/frame_input_hash.hpp"

#include "gpu/frame_timeline.hpp"
#include "gpu/work_slicer.hpp"

#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"

#include <fmt/format.h>

#include <array>
#include <cstring>

namespace avgen::rendering {

namespace {
constexpr const char* kErrorBody = R"(
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let stripe = step(0.5, fract((uv.x + uv.y) * 8.0 + sys.time * 0.5));
    return vec4<f32>(mix(vec3<f32>(1.0, 0.0, 1.0), vec3<f32>(0.1, 0.0, 0.1), stripe), 1.0);
}
)";
// ADR-3390: the picture under a fading post or late layer, texel for texel.
constexpr const char* kInputModule = R"(
@group(0) @binding(0) var picture: texture_2d<f32>;
@vertex fn vs_main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4<f32> {
    return vec4<f32>(f32(i32(i & 1u) * 4 - 1), f32(i32(i >> 1u) * 4 - 1), 0.0, 1.0);
}
@fragment fn fs_main(@builtin(position) at: vec4<f32>) -> @location(0) vec4<f32> {
    return textureLoad(picture, vec2<i32>(at.xy), 0);
}
)";
// ADR-3399: a persistent target's old picture in its new size. textureLoad, no sampler: a target may hold numbers, and
// a value between two of them was never one.
constexpr const char* kScaleModule = R"(
@group(0) @binding(0) var before: texture_2d<f32>;
struct Out { @builtin(position) at: vec4<f32>, @location(0) uv: vec2<f32> }
@vertex fn vs_main(@builtin(vertex_index) i: u32) -> Out {
    let p = vec2<f32>(f32(i32(i & 1u) * 4 - 1), f32(i32(i >> 1u) * 4 - 1));
    return Out(vec4<f32>(p, 0.0, 1.0), vec2<f32>(0.5 + 0.5 * p.x, 0.5 - 0.5 * p.y));
}
@fragment fn fs_main(in: Out) -> @location(0) vec4<f32> {
    return textureLoad(before, vec2<i32>(in.uv * vec2<f32>(textureDimensions(before))), 0);
}
)";
}

ShaderLayerGpu::ShaderLayerGpu(gpu::Context& context, gpu::ShaderLibrary& shaders, std::uint32_t id)
    : context_(context), shaders_(shaders), id_(id) {
    wgpu::SamplerDescriptor sdesc{};
    sdesc.label = "shader-layer-sampler";
    sdesc.addressModeU = wgpu::AddressMode::ClampToEdge;
    sdesc.addressModeV = wgpu::AddressMode::ClampToEdge;
    sdesc.magFilter = wgpu::FilterMode::Linear;
    sdesc.minFilter = wgpu::FilterMode::Linear;
    sampler_ = context_.device().CreateSampler(&sdesc);
    black_ = gpu::solidTexture(context_, 0, 0, 0, 255, false, "shader-layer-black");
}

Result<wgpu::ShaderModule> ShaderLayerGpu::compileModule(const std::string& source, const std::string& label) {
    return shaders_.compile(source, label);
}

Result<void> ShaderLayerGpu::compile(const shaders::ShaderLayer& layer) {
    const std::string label = "user:" + layer.name + "#" + std::to_string(id_);
    auto module = compileModule(layer.moduleSource, label);
    if (!module) {
        error_ = module.error().message;
        if (!module_) {
            // No good module yet: fall back to the error shader with the same bindings.
            const std::string fallback = shaders::generateModuleSource(layer.parsed.description, kErrorBody);
            auto fb = compileModule(fallback, label + ":error");
            if (!fb) {
                return fail("shader '{}' failed and so did the fallback: {}", layer.name, fb.error().message);
            }
            module = fb;
            drawsError_ = true;
        } else {
            version_ = layer.version;
            return std::unexpected(module.error());
        }
    } else {
        error_.clear();
        drawsError_ = false;
    }

    // Bind group layout: std, inputs, sampler, inputImage, audioSpectrum, one per named target; with "DEPTH", the depth
    // and the camera; last audioWaveform.
    std::vector<wgpu::BindGroupLayoutEntry> entries;
    auto uniform = [&](std::uint32_t binding) {
        wgpu::BindGroupLayoutEntry e{};
        e.binding = binding;
        e.visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
        e.buffer.type = wgpu::BufferBindingType::Uniform;
        entries.push_back(e);
    };
    auto texture = [&](std::uint32_t binding) {
        wgpu::BindGroupLayoutEntry e{};
        e.binding = binding;
        e.visibility = wgpu::ShaderStage::Fragment;
        e.texture.sampleType = wgpu::TextureSampleType::Float;
        e.texture.viewDimension = wgpu::TextureViewDimension::e2D;
        entries.push_back(e);
    };
    uniform(0);
    uniform(1);
    {
        wgpu::BindGroupLayoutEntry e{};
        e.binding = 2;
        e.visibility = wgpu::ShaderStage::Fragment;
        e.sampler.type = wgpu::SamplerBindingType::Filtering;
        entries.push_back(e);
    }
    texture(3);
    texture(4);
    std::uint32_t binding = 5;
    for (const auto& pass : layer.parsed.description.passes) {
        if (!pass.target.empty()) {
            texture(binding++);
        }
    }
    if (!layer.parsed.description.image.empty()) { // ADR-3394
        texture(binding++);
    }
    if (layer.parsed.description.depth) {
        texture(binding++);
        entries.back().texture.sampleType = wgpu::TextureSampleType::Depth;
        uniform(binding++);
    }
    texture(binding);
    wgpu::BindGroupLayoutDescriptor ldesc{};
    ldesc.label = "shader-layer-layout";
    ldesc.entryCount = entries.size();
    ldesc.entries = entries.data();
    wgpu::BindGroupLayout newLayout = context_.device().CreateBindGroupLayout(&ldesc);
    wgpu::PipelineLayoutDescriptor pdesc{};
    pdesc.bindGroupLayoutCount = 1;
    pdesc.bindGroupLayouts = &newLayout;
    wgpu::PipelineLayout newPipelineLayout = context_.device().CreatePipelineLayout(&pdesc);

    module_ = *module;
    layout_ = newLayout;
    pipelineLayout_ = newPipelineLayout;
    pipelines_.clear();
    preparing_.clear();
    description_ = layer.parsed.description;
    version_ = layer.version;
    targetsVersion_ = 0; // force target rebuild (pass list may have changed)

    // Uniform buffers: std per pass, inputs shared.
    stdBuffers_.clear();
    for (std::size_t i = 0; i < description_.passes.size(); ++i) {
        wgpu::BufferDescriptor bdesc{};
        bdesc.label = "shader-layer-std";
        bdesc.size = sizeof(shaders::StdUniforms);
        bdesc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        stdBuffers_.push_back(context_.device().CreateBuffer(&bdesc));
    }
    inputsBufferSize_ = std::max<std::size_t>(layer.layout.size, 16);
    wgpu::BufferDescriptor idesc{};
    idesc.label = "shader-layer-inputs";
    idesc.size = inputsBufferSize_;
    idesc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
    inputsBuffer_ = context_.device().CreateBuffer(&idesc);

    makeScalePipelines();

    sceneCameraBuffer_ = nullptr;
    noDepth_ = nullptr;
    if (description_.depth) {
        wgpu::BufferDescriptor cdesc{};
        cdesc.label = "shader-layer-camera";
        cdesc.size = sizeof(shaders::SceneCameraUniforms);
        cdesc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        sceneCameraBuffer_ = context_.device().CreateBuffer(&cdesc);
        wgpu::TextureDescriptor tdesc{};
        tdesc.label = "shader-layer-no-depth";
        tdesc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::RenderAttachment;
        tdesc.dimension = wgpu::TextureDimension::e2D;
        tdesc.size = {1, 1, 1};
        tdesc.format = wgpu::TextureFormat::Depth24Plus;
        noDepth_ = context_.device().CreateTexture(&tdesc).CreateView();
    }

    if (!error_.empty()) {
        return fail("{}", error_);
    }
    return {};
}

void ShaderLayerGpu::describePipeline(std::uint32_t key,
                                      const std::function<void(const wgpu::RenderPipelineDescriptor&)>& use) const {
    wgpu::ColorTargetState colorTarget{};
    colorTarget.format = static_cast<wgpu::TextureFormat>(key & 0xFFFFu);
    colorTarget.writeMask = wgpu::ColorWriteMask::All;
    // ADR-3390: mix(what is there, the layer, opacity) in every channel, the opacity being the pass's blend constant.
    // What the layer writes in alpha never was a coverage and is not made one.
    wgpu::BlendState blend{};
    blend.color.operation = wgpu::BlendOperation::Add;
    blend.color.srcFactor = wgpu::BlendFactor::Constant;
    blend.color.dstFactor = wgpu::BlendFactor::OneMinusConstant;
    blend.alpha = blend.color;
    if ((key & kBlended) != 0) {
        colorTarget.blend = &blend;
    }
    wgpu::FragmentState fragment{};
    fragment.module = module_;
    fragment.entryPoint = "fs_main";
    fragment.targetCount = 1;
    fragment.targets = &colorTarget;
    wgpu::DepthStencilState depth{};
    depth.format = wgpu::TextureFormat::Depth24Plus;
    depth.depthWriteEnabled = wgpu::OptionalBool::False;
    depth.depthCompare = wgpu::CompareFunction::Always;
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = (key & kBlended) != 0 ? "shader-layer-fade-pipeline" : "shader-layer-pipeline";
    desc.layout = pipelineLayout_;
    desc.vertex.module = module_;
    desc.vertex.entryPoint = "vs_main";
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.cullMode = wgpu::CullMode::None;
    desc.depthStencil = (key & kWithDepth) != 0 ? &depth : nullptr;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    use(desc);
}

void ShaderLayerGpu::prepare(wgpu::TextureFormat outputFormat) {
    if (!module_) {
        return;
    }
    std::vector<std::uint32_t> keys{static_cast<std::uint32_t>(outputFormat), static_cast<std::uint32_t>(outputFormat) | kBlended};
    for (const auto& pass : description_.passes) {
        if (!pass.target.empty()) {
            keys.push_back(static_cast<std::uint32_t>(pass.floatFormat ? wgpu::TextureFormat::RGBA16Float
                                                                       : wgpu::TextureFormat::RGBA8Unorm));
        }
    }
    for (const std::uint32_t key : keys) {
        if (pipelines_.contains(key) || preparing_.contains(key)) {
            continue;
        }
        auto slot = std::make_shared<gpu::BackgroundPipeline>();
        preparing_[key] = slot;
        describePipeline(key, [&](const wgpu::RenderPipelineDescriptor& desc) {
            gpu::startBackgroundRenderPipeline(context_.device(), &desc, slot);
        });
    }
}

std::size_t ShaderLayerGpu::pipelinesPending() const {
    std::size_t pending = 0;
    for (const auto& [key, slot] : preparing_) {
        pending += slot->done ? 0 : 1;
    }
    return pending;
}

Result<wgpu::RenderPipeline> ShaderLayerGpu::pipelineFor(wgpu::TextureFormat format, bool withDepth, bool blended) {
    const std::uint32_t key = static_cast<std::uint32_t>(format) | (withDepth ? kWithDepth : 0u) | (blended ? kBlended : 0u);
    if (auto it = pipelines_.find(key); it != pipelines_.end()) {
        return it->second;
    }
    if (auto it = preparing_.find(key); it != preparing_.end() && it->second->done) {
        const auto slot = it->second;
        preparing_.erase(it);
        if (!slot->failed) {
            pipelines_[key] = slot->pipeline;
            return slot->pipeline;
        }
        // Made again below, where its error is caught and reported.
    }
    context_.device().PushErrorScope(wgpu::ErrorFilter::Validation);
    wgpu::RenderPipeline pipeline;
    describePipeline(key, [&](const wgpu::RenderPipelineDescriptor& desc) {
        pipeline = gpu::createRenderPipeline(context_.device(), &desc);
    });
    std::string error;
    auto future = context_.device().PopErrorScope(
        wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView msg) {
            if (type != wgpu::ErrorType::NoError) {
                error = gpu::Context::toString(msg);
            }
        });
    context_.waitFor(future);
    if (!error.empty() || !pipeline) {
        error_ = "pipeline: " + error;
        return fail("shader layer pipeline failed: {}", error);
    }
    pipelines_[key] = pipeline;
    return pipeline;
}

void ShaderLayerGpu::makeScalePipelines() {
    for (const auto& pass : description_.passes) {
        const wgpu::TextureFormat format = pass.floatFormat ? wgpu::TextureFormat::RGBA16Float : wgpu::TextureFormat::RGBA8Unorm;
        if (pass.target.empty() || !pass.persistent || scalePipelines_.contains(format)) {
            continue;
        }
        auto module = shaders_.compile(kScaleModule, "shader-layer-scale");
        if (!module) {
            log::error("shader layers: {}", module.error().message);
            return;
        }
        wgpu::ColorTargetState target{};
        target.format = format;
        wgpu::FragmentState fragment{};
        fragment.module = *module;
        fragment.entryPoint = "fs_main";
        fragment.targetCount = 1;
        fragment.targets = &target;
        wgpu::RenderPipelineDescriptor desc{};
        desc.label = "shader-layer-scale";
        desc.vertex.module = *module;
        desc.vertex.entryPoint = "vs_main";
        desc.fragment = &fragment;
        scalePipelines_[format] = gpu::createRenderPipeline(context_.device(), &desc);
    }
}

void ShaderLayerGpu::scaleInto(wgpu::CommandEncoder& encoder, const Target& from, const Target& to) {
    const auto pipeline = scalePipelines_.find(to.format);
    if (pipeline == scalePipelines_.end() || !pipeline->second) {
        return; // it starts black, and the error was said
    }
    wgpu::BindGroupEntry entry{};
    entry.binding = 0;
    entry.textureView = from.readView();
    wgpu::BindGroupDescriptor group{};
    group.label = "shader-layer-scale";
    group.layout = pipeline->second.GetBindGroupLayout(0);
    group.entryCount = 1;
    group.entries = &entry;
    wgpu::RenderPassColorAttachment color{};
    color.view = to.readView(); // what the coming frame reads as the frame before it
    color.loadOp = wgpu::LoadOp::Clear;
    color.storeOp = wgpu::StoreOp::Store;
    wgpu::RenderPassDescriptor desc{};
    desc.label = "shader-layer-scale";
    desc.colorAttachmentCount = 1;
    desc.colorAttachments = &color;
    wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&desc);
    pass.SetPipeline(pipeline->second);
    pass.SetBindGroup(0, context_.device().CreateBindGroup(&group));
    pass.Draw(3);
    pass.End();
}

void ShaderLayerGpu::ensureTargets(const ShaderFrameContext& ctx, wgpu::CommandEncoder* encoder) {
    const bool sameShader = targetsVersion_ == version_;
    if (sameShader && ((targetsWidth_ == ctx.width && targetsHeight_ == ctx.height) || encoder == nullptr)) {
        return;
    }
    std::vector<Target> before = std::move(targets_); // of the same passes, in the same order, when it is the same shader
    targets_.clear();
    for (const auto& pass : description_.passes) {
        if (pass.target.empty()) {
            continue;
        }
        Target t;
        t.name = pass.target;
        t.persistent = pass.persistent;
        t.format = pass.floatFormat ? wgpu::TextureFormat::RGBA16Float : wgpu::TextureFormat::RGBA8Unorm;
        auto w = shaders::evaluateSizeExpression(pass.widthExpr, ctx.width, ctx.height);
        auto h = shaders::evaluateSizeExpression(pass.heightExpr, ctx.width, ctx.height);
        t.width = w ? *w : ctx.width;
        t.height = h ? *h : ctx.height;
        Target* held = sameShader && t.persistent ? &before[targets_.size()] : nullptr; // ADR-3399
        if (held != nullptr && held->width == t.width && held->height == t.height) {
            targets_.push_back(std::move(*held)); // both copies, and which one is current
            continue;
        }
        const int copies = t.persistent ? 2 : 1;
        for (int i = 0; i < copies; ++i) {
            wgpu::TextureDescriptor desc{};
            desc.label = pass.target.c_str();
            desc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
            desc.dimension = wgpu::TextureDimension::e2D;
            desc.size = {t.width, t.height, 1};
            desc.format = t.format;
            t.textures[i] = context_.device().CreateTexture(&desc);
            t.views[i] = t.textures[i].CreateView();
        }
        if (held != nullptr) {
            t.current = held->current;
            scaleInto(*encoder, *held, t);
        }
        targets_.push_back(std::move(t));
    }
    targetsVersion_ = version_;
    targetsWidth_ = ctx.width;
    targetsHeight_ = ctx.height;
}

wgpu::BindGroup ShaderLayerGpu::makeBindGroup(std::size_t passIndex, const ShaderFrameContext& ctx,
                                              const Target* writing) {
    std::vector<wgpu::BindGroupEntry> entries;
    auto add = [&](std::uint32_t binding) -> wgpu::BindGroupEntry& {
        wgpu::BindGroupEntry e{};
        e.binding = binding;
        entries.push_back(e);
        return entries.back();
    };
    {
        auto& e = add(0);
        e.buffer = stdBuffers_[passIndex];
        e.size = sizeof(shaders::StdUniforms);
    }
    {
        auto& e = add(1);
        e.buffer = inputsBuffer_;
        e.size = inputsBufferSize_;
    }
    add(2).sampler = sampler_;
    add(3).textureView = ctx.inputImage ? ctx.inputImage : black_.view;
    add(4).textureView = ctx.audioSpectrum ? ctx.audioSpectrum : black_.view;
    std::uint32_t binding = 5;
    for (const auto& target : targets_) {
        // A target that is not persistent has one texture, which a pass cannot read while it draws into it: the
        // whole frame would be refused. That pass reads black there instead.
        const bool drawnNow = &target == writing && !target.persistent;
        add(binding++).textureView = drawnNow ? black_.view : target.readView();
    }
    if (!description_.image.empty()) { // ADR-3394
        add(binding++).textureView = ctx.layerImage ? ctx.layerImage : black_.view;
    }
    if (description_.depth) {
        add(binding++).textureView = ctx.sceneDepth ? ctx.sceneDepth : noDepth_;
        auto& e = add(binding++);
        e.buffer = sceneCameraBuffer_;
        e.size = sizeof(shaders::SceneCameraUniforms);
    }
    add(binding).textureView = ctx.audioWaveform ? ctx.audioWaveform : black_.view;
    wgpu::BindGroupDescriptor desc{};
    desc.label = "shader-layer-bind-group";
    desc.layout = layout_;
    desc.entryCount = entries.size();
    desc.entries = entries.data();
    return context_.device().CreateBindGroup(&desc);
}

void ShaderLayerGpu::writeUniforms(std::size_t passIndex, const shaders::ShaderLayer& layer,
                                   const ShaderFrameContext& ctx, std::uint32_t passWidth, std::uint32_t passHeight) {
    shaders::StdUniforms u = layer.std;
    u.passIndex = static_cast<float>(passIndex);
    u.frameIndex = u.frameIndex >= firstFrame_ ? u.frameIndex - firstFrame_ : u.frameIndex; // ADR-3390 (a clock set back counts as it says)
    u.renderSize[0] = static_cast<float>(ctx.width);
    u.renderSize[1] = static_cast<float>(ctx.height);
    u.passSize[0] = static_cast<float>(passWidth);
    u.passSize[1] = static_cast<float>(passHeight);
    gpu::writeBuffer(context_.queue(), stdBuffers_[passIndex], 0, &u, sizeof(u));
    writeSceneCamera(ctx);
    if (passIndex == 0) {
        std::vector<std::uint8_t> bytes = layer.packedInputs;
        bytes.resize(inputsBufferSize_, 0);
        gpu::writeBuffer(context_.queue(), inputsBuffer_, 0, bytes.data(), bytes.size());
    }
}

void ShaderLayerGpu::writeSceneCamera(const ShaderFrameContext& ctx) {
    if (!description_.depth) {
        return;
    }
    shaders::SceneCameraUniforms camera = ctx.sceneCamera;
    camera.available = ctx.sceneDepth ? 1.0f : 0.0f;
    gpu::writeBuffer(context_.queue(), sceneCameraBuffer_, 0, &camera, sizeof(camera));
}

// ADR-3390: see `noteFadedOut`. `readView` is what the coming frame reads as the frame before it.
void ShaderLayerGpu::startOver(wgpu::CommandEncoder& encoder, float frameIndex) {
    bool any = false;
    for (const Target& target : targets_) {
        if (!target.persistent) {
            continue;
        }
        any = true;
        wgpu::RenderPassColorAttachment color{};
        color.view = target.readView();
        color.loadOp = wgpu::LoadOp::Clear;
        color.storeOp = wgpu::StoreOp::Store;
        wgpu::RenderPassDescriptor desc{};
        desc.label = "shader-layer-start-over";
        desc.colorAttachmentCount = 1;
        desc.colorAttachments = &color;
        encoder.BeginRenderPass(&desc).End();
    }
    if (any) {
        firstFrame_ = frameIndex;
    }
}

void ShaderLayerGpu::renderPasses(wgpu::CommandEncoder& encoder, const shaders::ShaderLayer& layer,
                                  const ShaderFrameContext& ctx) {
    if (!module_ || ctx.width == 0 || ctx.height == 0) {
        return;
    }
    ensureTargets(ctx, &encoder);
    if (fadedOut_) {
        fadedOut_ = false;
        startOver(encoder, layer.std.frameIndex);
    }
    std::size_t targetIndex = 0;
    for (std::size_t passIndex = 0; passIndex < description_.passes.size(); ++passIndex) {
        const auto& pass = description_.passes[passIndex];
        if (pass.target.empty()) {
            continue; // output pass: drawn by drawOutput
        }
        Target& target = targets_[targetIndex++];
        auto pipeline = pipelineFor(target.format, false);
        if (!pipeline) {
            return;
        }
        writeUniforms(passIndex, layer, ctx, target.width, target.height);
        wgpu::BindGroup group = makeBindGroup(passIndex, ctx, &target);
        wgpu::RenderPassColorAttachment color{};
        color.view = target.writeView();
        color.loadOp = wgpu::LoadOp::Clear;
        color.storeOp = wgpu::StoreOp::Store;
        wgpu::RenderPassDescriptor rpDesc{};
        rpDesc.label = "shader-layer-pass";
        rpDesc.colorAttachmentCount = 1;
        rpDesc.colorAttachments = &color;
        rpDesc.timestampWrites = ctx.timeline != nullptr ? ctx.timeline->mark("shaderlayer") : nullptr;
        // ADR-3274: a label per layer and pass, so each one's cost is its own
        const std::string cost = fmt::format("shader-layer {} pass {}", layer.id, passIndex);
        rpDesc.label = cost.c_str();
        gpu::encodePass(ctx.timeline, encoder, rpDesc, target.width, target.height, [&](wgpu::RenderPassEncoder& rp, bool) {
            rp.SetPipeline(*pipeline);
            rp.SetBindGroup(0, group);
            rp.Draw(3);
        });
        if (target.persistent) {
            target.current = 1 - target.current; // what we just wrote becomes next frame's read view
        }
    }
}

void ShaderLayerGpu::drawOutput(wgpu::RenderPassEncoder& pass, wgpu::TextureFormat targetFormat, bool withDepth,
                                const shaders::ShaderLayer& layer, const ShaderFrameContext& ctx) {
    if (!module_ || description_.passes.empty()) {
        return;
    }
    ensureTargets(ctx, nullptr); // renderPasses made them for this size
    const bool blended = layer.opacity < 1.0f; // ADR-3390
    auto pipeline = pipelineFor(targetFormat, withDepth, blended);
    if (!pipeline) {
        return;
    }
    const std::size_t passIndex = description_.passes.size() - 1;
    writeUniforms(passIndex, layer, ctx, ctx.width, ctx.height);
    if (description_.passes.size() == 1) {
        // Single-pass layer: inputs were not written by renderPasses.
        std::vector<std::uint8_t> bytes = layer.packedInputs;
        bytes.resize(inputsBufferSize_, 0);
        gpu::writeBuffer(context_.queue(), inputsBuffer_, 0, bytes.data(), bytes.size());
    }
    wgpu::BindGroup group = makeBindGroup(passIndex, ctx, nullptr);
    pass.SetPipeline(*pipeline);
    if (blended) {
        const double o = layer.opacity;
        const wgpu::Color constant{o, o, o, o};
        pass.SetBlendConstant(&constant);
    }
    pass.SetBindGroup(0, group);
    pass.Draw(3);
}

// ---- stack --------------------------------------------------------------------------------

ShaderStack::ShaderStack(gpu::Context& context, gpu::ShaderLibrary& shaders) : context_(context), shaders_(shaders) {}

void ShaderStack::sync(const shaders::ShaderLayerSet& layers) {
    // ADR-3390: a frame after the one that compiled them. Begun in that frame, the pipelines it draws with would wait
    // behind these.
    if (prepares_ && !toPrepare_.empty()) {
        for (const std::uint32_t id : toPrepare_) {
            if (auto* layer = find(id)) {
                layer->prepare(outputFormat_);
            }
        }
        if (auto r = ensureInputPipeline(outputFormat_); !r) {
            log::error("shader layers: {}", r.error().message);
        }
    }
    toPrepare_.clear();
    std::vector<std::uint32_t> present;
    for (const auto& layer : layers.layers()) {
        if (layer->stage == shaders::LayerStage::Surface) {
            continue; // ADR-3345: rendering/surface_shaders.cpp draws it, on the model
        }
        present.push_back(layer->id);
        auto it = layers_.find(layer->id);
        if (it == layers_.end()) {
            it = layers_.emplace(layer->id, std::make_unique<ShaderLayerGpu>(context_, shaders_, layer->id)).first;
        }
        if (it->second->version() != layer->version) {
            if (auto r = it->second->compile(*layer); !r) {
                log::error("shader '{}': {}", layer->name, r.error().message);
            }
            toPrepare_.push_back(layer->id);
        }
    }
    for (auto it = layers_.begin(); it != layers_.end();) {
        if (std::find(present.begin(), present.end(), it->first) == present.end()) {
            it = layers_.erase(it);
        } else {
            ++it;
        }
    }
}

ShaderLayerGpu* ShaderStack::find(std::uint32_t id) {
    auto it = layers_.find(id);
    return it == layers_.end() ? nullptr : it->second.get();
}

std::size_t ShaderStack::pipelinesPending() const {
    std::size_t pending = 0;
    for (const auto& [id, layer] : layers_) {
        pending += layer->pipelinesPending();
    }
    return pending;
}

Result<void> ShaderStack::ensureInputPipeline(wgpu::TextureFormat targetFormat) {
    if (inputPipeline_ && inputPipelineFormat_ == targetFormat) {
        return {};
    }
    auto module = shaders_.compile(kInputModule, "shader-layer-input");
    if (!module) {
        return std::unexpected(module.error());
    }
    wgpu::ColorTargetState target{};
    target.format = targetFormat;
    wgpu::FragmentState fragment{};
    fragment.module = *module;
    fragment.entryPoint = "fs_main";
    fragment.targetCount = 1;
    fragment.targets = &target;
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = "shader-layer-input";
    desc.vertex.module = *module;
    desc.vertex.entryPoint = "vs_main";
    desc.fragment = &fragment;
    inputPipeline_ = gpu::createRenderPipeline(context_.device(), &desc);
    if (!inputPipeline_) {
        return fail("the shader layers' input pipeline did not build");
    }
    inputPipelineFormat_ = targetFormat;
    return {};
}

Result<void> ShaderStack::drawInput(wgpu::RenderPassEncoder& pass, wgpu::TextureFormat targetFormat, const wgpu::TextureView& input) {
    const wgpu::Device& device = context_.device();
    if (auto r = ensureInputPipeline(targetFormat); !r) {
        return r;
    }
    wgpu::BindGroupEntry entry{};
    entry.binding = 0;
    entry.textureView = input;
    wgpu::BindGroupDescriptor desc{};
    desc.label = "shader-layer-input";
    desc.layout = inputPipeline_.GetBindGroupLayout(0);
    desc.entryCount = 1;
    desc.entries = &entry;
    pass.SetPipeline(inputPipeline_);
    pass.SetBindGroup(0, device.CreateBindGroup(&desc));
    pass.Draw(3);
    return {};
}

std::string ShaderStack::errorFor(std::uint32_t id) const {
    auto it = layers_.find(id);
    return it == layers_.end() ? std::string{} : it->second->error();
}

} // namespace avgen::rendering
