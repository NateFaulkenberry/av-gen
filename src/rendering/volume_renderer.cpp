#include "rendering/volume_renderer.hpp"
#include "rendering/volume_features.hpp"
#include "rendering/volume_shadow_choice.hpp"
#include "gpu/frame_input_hash.hpp"

#include "gpu/pipeline_compile.hpp"
#include "gpu/resource_stats.hpp"

#include "core/vortex.hpp"

#include "rendering/field_uniforms.hpp"

#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/frame_timeline.hpp"
#include "gpu/work_slicer.hpp"
#include "gpu/shader_library.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

namespace avgen::rendering {

namespace {
// Mirrors ParticleRenderer::kMaxGlowSystems / kGlowBufferSize (ADR-040). Kept as plain constants
// rather than an include so the volume renderer does not depend on the particle renderer.
constexpr std::uint32_t kMaxParticleGlowSystems = 8;
constexpr std::uint64_t kParticleGlowBytes = kMaxParticleGlowSystems * 32;
} // namespace

namespace {

// ADR-139: the march target's size at a given resolution scale. 0.5 reproduces the historical
// `(v + 1) / 2` exactly for every v, so the shipped half-resolution march is bit-identical to
// what it was before the scale became a parameter.
std::uint32_t scaledOf(std::uint32_t v, float scale) {
    const float s = std::clamp(scale, 0.05f, 1.0f);
    const auto scaled = static_cast<std::uint32_t>(std::ceil(static_cast<float>(v) * s - 1e-4f));
    return std::max<std::uint32_t>(scaled, 1);
}

} // namespace

struct VolumeRenderer::Impl {
    Impl(gpu::Context& c, gpu::ShaderLibrary& s) : context(c), shaders(s) {}

    Result<void> createPipelines(const wgpu::ShaderModule& module, bool start = false); // ADR-1562: start at init
    Result<wgpu::RenderPipeline> finish(const wgpu::RenderPipelineDescriptor& desc, const char* label);
    Result<void> ensureTarget(std::uint32_t width, std::uint32_t height, float scale);
    void rebuildGroups(const wgpu::TextureView& sceneDepth, const wgpu::TextureView& froxel,
                       const wgpu::TextureView& cloudColour, const wgpu::TextureView& cloudDepth);

    gpu::Context& context;
    gpu::ShaderLibrary& shaders;
    wgpu::TextureFormat colorFormat = wgpu::TextureFormat::Undefined;
    wgpu::BindGroupLayout frameLayout;
    wgpu::BindGroupLayout volumeLayout;
    wgpu::PipelineLayout pipelineLayout;
    wgpu::RenderPipeline marchPipeline;
    // ADR-3383: the march without the self-shadow march and the kinds that are not a fog, built the first time a frame
    // can take it. While it compiles in the background (`deferPipelines`, the live editor) the general one draws.
    wgpu::ShaderModule module;
    // A march with some of its overrides off (rendering/volume_features.hpp).
    struct SpecialMarch {
        const char* label;
        std::array<const char*, 2> off;
        wgpu::RenderPipeline pipeline;
        std::shared_ptr<gpu::BackgroundPipeline> background;
        bool failed = false;
    };
    SpecialMarch plain{"volume-march-plain", {"VOL_SELF_SHADOW", "VOL_KINDS"}, {}, {}, false};
    SpecialMarch smoke{"volume-march-smoke", {"VOL_AIR_SHADOW", "VOL_STORMS"}, {}, {}, false}; // ADR-3384
    bool deferPipelines = false;
    VolumeMarch marchKind = VolumeMarch::General; // what draws this frame
    bool ensureMarch(SpecialMarch& march);
    void keepMarch(const SpecialMarch& march) const;
    wgpu::RenderPipeline compositePipeline;
    wgpu::Buffer uniforms;
    wgpu::Buffer fieldBlock;
    wgpu::Buffer particleGlow; // ADR-040: the emissive aggregates of the particle systems
    gpu::RenderTarget half;
    wgpu::BindGroup marchGroup;
    wgpu::BindGroup compositeGroup;
    wgpu::Texture placeholder;      // 1x1 stand-in for binding 4 in the march pass
    wgpu::TextureView placeholderView;
    wgpu::TextureView boundDepth;
    wgpu::TextureView boundFroxel; // ADR-2217
    wgpu::TextureView boundCloudColour; // ADR-2581
    wgpu::TextureView boundCloudDepth;
    wgpu::Texture cloudColourPlaceholder; // 1x1 stand-ins the composite binds and never reads without cloudDepth
    wgpu::TextureView cloudColourPlaceholderView;
    wgpu::Texture cloudDepthPlaceholder;
    wgpu::TextureView cloudDepthPlaceholderView;
    wgpu::Sampler froxelSampler;
    wgpu::Texture froxelPlaceholder; // a 1x1x1 grid the composite binds and never samples when the grid is off
    wgpu::TextureView froxelPlaceholderView;
    bool marchThisFrame = false;
    gpu::FrameTimeline* timeline = nullptr;
    double lastMs = -1.0;
    double lastMarchMs = -1.0;
    double lastCompositeMs = -1.0;
    bool passThisFrame = false;
    bool activeThisFrame = false;
    std::uint32_t frameWidth = 0; // the composite's target
    std::uint32_t frameHeight = 0;
    bool initialised = false;
    // ADR-919: the step counts the tier's floor last raised, from and to, so the raise is logged
    // once when it starts or changes rather than every frame.
    int loggedFloorFrom = -1;
    std::set<std::string> warnedVolumeNames; // ADR-3176: a name that did not resolve, said once
    int loggedFloorTo = -1;
    std::uint32_t loggedShadowCap = 0; // ADR-3191: the wanted-volume count the cap's note was last said for
};

VolumeRenderer::VolumeRenderer(gpu::Context& context, gpu::ShaderLibrary& shaders)
    : impl_(std::make_unique<Impl>(context, shaders)) {}

VolumeRenderer::~VolumeRenderer() = default;

bool VolumeRenderer::enabled(const scene::Environment& environment) {
    // ADR-387: the vortex moved out of `Environment` and into the atmospheric effects, so this
    // overload can no longer see it. Kept for the fog-only callers; `enabled(scene)` below is the
    // one that knows about both.
    //
    // ADR-705: and it needs somewhere to march. `volumeMaxDistance` 0 is "the air has a density and
    // no march carries it" -- the surface pass then integrates the whole ray in closed form, under
    // the same law, which is what a scene that only ever wanted distance fog asks for. Without this
    // gate such a scene would pay for a fullscreen march that stops after one centimetre.
    return environment.volumeDensity > 0.0f && environment.volumeMaxDistance > 0.0f;
}

bool VolumeRenderer::enabled(const scene::Scene& scene) {
    // ADR-2217: with volumetric lighting on, the composite runs for the froxel grid even when nothing is
    // marched (an environment whose air the grid carries and no placed media).
    return enabled(scene.environment) || scene.atmospherics.mediumCount > 0 || volumetricLightActive(scene);
}

float VolumeRenderer::surfaceFogStart(const scene::Scene& scene) {
    // ADR-2211/2217: with volumetric lighting on, the froxel grid carries the air out to its distance and the
    // surface fog takes over there -- one law, each metre counted once, whatever the march's own reach.
    if (volumetricLightActive(scene)) {
        return std::clamp(scene.environment.volumetricLight.distance, scene::kVolumetricLightMinDistance,
                          scene::kVolumetricLightMaxDistance);
    }
    // A surface-only environment (`volumeMaxDistance` 0, ADR-705) is the surface pass's alone, the
    // whole ray, whether or not a placed medium makes the march run -- see `marchReach` below.
    if (!enabled(scene) || scene.environment.volumeMaxDistance <= 0.0f) {
        return 0.0f;
    }
    // The same clamp `update()` gives `params1.w`, so the two sides agree on the handover to the bit.
    return std::max(scene.environment.volumeMaxDistance, 0.01f);
}

const gpu::RenderTarget& VolumeRenderer::target() const {
    return impl_->half;
}

Result<void> VolumeRenderer::init(wgpu::TextureFormat colorFormat, wgpu::TextureFormat depthFormat,
                                  const wgpu::BindGroupLayout& frameLayout, wgpu::Buffer fieldBlock,
                                  wgpu::Buffer particleGlow) {
    Impl& im = *impl_;
    const auto& device = im.context.device();
    im.colorFormat = colorFormat;
    im.frameLayout = frameLayout;
    im.fieldBlock = std::move(fieldBlock);
    if (!im.fieldBlock) {
        wgpu::BufferDescriptor desc{};
        desc.label = "volume-empty-field-block";
        desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        desc.size = FieldUniforms::kBufferSize;
        im.fieldBlock = device.CreateBuffer(&desc);
        const FieldBlock zero{};
        gpu::writeBuffer(im.context.queue(), im.fieldBlock, 0, &zero, sizeof(zero));
    }
    im.particleGlow = std::move(particleGlow);
    if (!im.particleGlow) {
        wgpu::BufferDescriptor desc{};
        desc.label = "volume-empty-particle-glow";
        desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        desc.size = kParticleGlowBytes;
        im.particleGlow = device.CreateBuffer(&desc);
        const std::array<float, kParticleGlowBytes / sizeof(float)> zero{};
        gpu::writeBuffer(im.context.queue(), im.particleGlow, 0, zero.data(), kParticleGlowBytes);
    }
    {
        wgpu::BufferDescriptor desc{};
        desc.label = "volume-uniforms";
        desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        desc.size = sizeof(VolumeUniforms);
        im.uniforms = device.CreateBuffer(&desc);
    }
    {
        // Group 1: 1 = VolumeUniforms, 2 = field block, 3 = scene depth, 4 = the half-res march
        // result. Binding 0 stays free (common.wgsl declares `object` there and nothing reads it).
        std::array<wgpu::BindGroupLayoutEntry, 9> entries{};
        entries[0].binding = 1;
        entries[0].visibility = wgpu::ShaderStage::Fragment;
        entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[0].buffer.minBindingSize = sizeof(VolumeUniforms);
        entries[1].binding = 2;
        entries[1].visibility = wgpu::ShaderStage::Fragment;
        entries[1].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[1].buffer.minBindingSize = FieldUniforms::kBufferSize;
        entries[2].binding = 3;
        entries[2].visibility = wgpu::ShaderStage::Fragment;
        entries[2].texture.sampleType = wgpu::TextureSampleType::Depth;
        entries[2].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        entries[3].binding = 4;
        entries[3].visibility = wgpu::ShaderStage::Fragment;
        entries[3].texture.sampleType = wgpu::TextureSampleType::UnfilterableFloat;
        entries[3].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        entries[4].binding = 5; // ADR-040 particle emissive aggregates
        entries[4].visibility = wgpu::ShaderStage::Fragment;
        entries[4].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        entries[4].buffer.minBindingSize = kParticleGlowBytes;
        entries[5].binding = 6; // ADR-2217: the integrated froxel grid
        entries[5].visibility = wgpu::ShaderStage::Fragment;
        entries[5].texture.sampleType = wgpu::TextureSampleType::Float;
        entries[5].texture.viewDimension = wgpu::TextureViewDimension::e3D;
        entries[6].binding = 7;
        entries[6].visibility = wgpu::ShaderStage::Fragment;
        entries[6].sampler.type = wgpu::SamplerBindingType::Filtering;
        entries[7].binding = 8; // ADR-2581: the cloud environment's colour (alpha = coverage), loaded not sampled
        entries[7].visibility = wgpu::ShaderStage::Fragment;
        entries[7].texture.sampleType = wgpu::TextureSampleType::UnfilterableFloat;
        entries[7].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        entries[8].binding = 9; // ADR-2581: and its march depth (R = the cloud's ray distance)
        entries[8].visibility = wgpu::ShaderStage::Fragment;
        entries[8].texture.sampleType = wgpu::TextureSampleType::UnfilterableFloat;
        entries[8].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "volume-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        im.volumeLayout = device.CreateBindGroupLayout(&desc);
    }
    {
        const std::array<wgpu::BindGroupLayout, 2> layouts = {im.frameLayout, im.volumeLayout};
        wgpu::PipelineLayoutDescriptor desc{};
        desc.label = "volume-pipeline-layout";
        desc.bindGroupLayoutCount = layouts.size();
        desc.bindGroupLayouts = layouts.data();
        im.pipelineLayout = device.CreatePipelineLayout(&desc);
    }
    {
        wgpu::SamplerDescriptor desc{};
        desc.label = "volume-froxel-sampler";
        desc.magFilter = wgpu::FilterMode::Linear;
        desc.minFilter = wgpu::FilterMode::Linear;
        desc.addressModeU = desc.addressModeV = desc.addressModeW = wgpu::AddressMode::ClampToEdge;
        im.froxelSampler = device.CreateSampler(&desc);
        wgpu::TextureDescriptor td{};
        td.label = "volume-froxel-placeholder";
        td.usage = wgpu::TextureUsage::TextureBinding;
        td.dimension = wgpu::TextureDimension::e3D;
        td.size = {1, 1, 1};
        td.format = wgpu::TextureFormat::RGBA16Float;
        im.froxelPlaceholder = device.CreateTexture(&td);
        im.froxelPlaceholderView = im.froxelPlaceholder.CreateView();
        wgpu::TextureDescriptor cd{};
        cd.label = "volume-cloud-colour-placeholder";
        cd.usage = wgpu::TextureUsage::TextureBinding;
        cd.dimension = wgpu::TextureDimension::e2D;
        cd.size = {1, 1, 1};
        cd.format = wgpu::TextureFormat::RGBA16Float;
        im.cloudColourPlaceholder = device.CreateTexture(&cd);
        im.cloudColourPlaceholderView = im.cloudColourPlaceholder.CreateView();
        cd.label = "volume-cloud-depth-placeholder";
        cd.format = wgpu::TextureFormat::RG32Float;
        im.cloudDepthPlaceholder = device.CreateTexture(&cd);
        im.cloudDepthPlaceholderView = im.cloudDepthPlaceholder.CreateView();
    }
    {
        // The march pass renders into the half-res texture, so it cannot also bind it; it binds
        // this 1x1 placeholder at binding 4 (fs_volume never reads it).
        wgpu::TextureDescriptor desc{};
        desc.label = "volume-placeholder";
        desc.usage = wgpu::TextureUsage::TextureBinding;
        desc.dimension = wgpu::TextureDimension::e2D;
        desc.size = {1, 1, 1};
        desc.format = colorFormat;
        im.placeholder = device.CreateTexture(&desc);
        im.placeholderView = im.placeholder.CreateView();
    }
    auto module = im.shaders.load("volume.wgsl");
    if (!module) {
        return std::unexpected(module.error());
    }
    if (auto r = im.createPipelines(*module, true); !r) {
        return r;
    }
    im.initialised = true;
    return {};
}

Result<void> VolumeRenderer::reload() {
    auto module = impl_->shaders.load("volume.wgsl");
    if (!module) {
        return std::unexpected(module.error());
    }
    return impl_->createPipelines(*module);
}

Result<wgpu::RenderPipeline> VolumeRenderer::Impl::finish(const wgpu::RenderPipelineDescriptor& desc,
                                                          const char* label) {
    const auto& device = context.device();
    device.PushErrorScope(wgpu::ErrorFilter::Validation);
    wgpu::RenderPipeline pipeline = gpu::createRenderPipeline(device, &desc);
    std::string error;
    auto future = device.PopErrorScope(
        wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView msg) {
            if (type != wgpu::ErrorType::NoError) {
                error = gpu::Context::toString(msg);
            }
        });
    context.waitFor(future);
    if (!error.empty() || !pipeline) {
        return fail("pipeline '{}' creation failed: {}", label, error);
    }
    return pipeline;
}

void VolumeRenderer::Impl::keepMarch(const SpecialMarch& march) const {
    // The next renderer's identical pipeline is then Dawn's at once (see gpu::retainPipeline).
    if (march.pipeline && std::getenv("AVGEN_NO_PIPELINE_RETAIN") == nullptr) {
        gpu::retainPipeline(context.device(), march.pipeline);
    }
}

bool VolumeRenderer::Impl::ensureMarch(SpecialMarch& march) {
    if (march.pipeline) {
        return true;
    }
    if (march.failed || !module) {
        return false;
    }
    if (!march.background) {
        wgpu::ColorTargetState target{};
        target.format = colorFormat;
        target.writeMask = wgpu::ColorWriteMask::All;
        std::array<wgpu::ConstantEntry, 2> off{}; // rendering/volume_features.hpp
        off[0].key = march.off[0];
        off[1].key = march.off[1];
        wgpu::FragmentState fragment{};
        fragment.module = module;
        fragment.entryPoint = "fs_volume";
        fragment.targetCount = 1;
        fragment.targets = &target;
        fragment.constantCount = off.size();
        fragment.constants = off.data();
        wgpu::RenderPipelineDescriptor desc{};
        desc.label = march.label;
        desc.layout = pipelineLayout;
        desc.vertex.module = module;
        desc.vertex.entryPoint = "vs_volume";
        desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
        desc.primitive.cullMode = wgpu::CullMode::None;
        desc.multisample.count = 1;
        desc.multisample.mask = 0xFFFFFFFFu;
        desc.fragment = &fragment;
        if (deferPipelines) {
            march.background = std::make_shared<gpu::BackgroundPipeline>();
            gpu::startBackgroundRenderPipeline(context.device(), &desc, march.background);
            return false;
        }
        auto made = finish(desc, march.label);
        if (!made) {
            log::warn("volume: the pipeline '{}' failed ({}); the general one draws", march.label,
                      made.error().message);
            march.failed = true;
            return false;
        }
        march.pipeline = *made;
        keepMarch(march);
        return true;
    }
    if (!march.background->done) {
        return false;
    }
    if (march.background->failed) {
        log::warn("volume: the pipeline '{}' failed in the background ({}); the general one draws", march.label,
                  march.background->error);
        march.failed = true;
        return false;
    }
    march.pipeline = march.background->pipeline;
    return true;
}

Result<void> VolumeRenderer::Impl::createPipelines(const wgpu::ShaderModule& source, bool start) {
    // The march pass writes the half-res target unblended.
    wgpu::ColorTargetState marchTarget{};
    marchTarget.format = colorFormat;
    marchTarget.writeMask = wgpu::ColorWriteMask::All;
    wgpu::FragmentState marchFragment{};
    marchFragment.module = source;
    marchFragment.entryPoint = "fs_volume";
    marchFragment.targetCount = 1;
    marchFragment.targets = &marchTarget;
    wgpu::RenderPipelineDescriptor marchDesc{};
    marchDesc.label = "volume-march";
    marchDesc.layout = pipelineLayout;
    marchDesc.vertex.module = source;
    marchDesc.vertex.entryPoint = "vs_volume";
    marchDesc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    marchDesc.primitive.cullMode = wgpu::CullMode::None;
    marchDesc.multisample.count = 1;
    marchDesc.multisample.mask = 0xFFFFFFFFu;
    marchDesc.fragment = &marchFragment;
    if (start) {
        gpu::startRenderPipeline(context.device(), &marchDesc, &marchPipeline); // ADR-1562: the heavy one
    }
    auto march = start ? Result<wgpu::RenderPipeline>(wgpu::RenderPipeline{}) : finish(marchDesc, "volume-march");
    if (!march) {
        return std::unexpected(march.error());
    }

    // The composite pass adds the in-scattered light and attenuates what is already there:
    // rgb = scatter + hdr * transmittance, alpha untouched.
    wgpu::BlendState blend{};
    blend.color.operation = wgpu::BlendOperation::Add;
    blend.color.srcFactor = wgpu::BlendFactor::One;
    blend.color.dstFactor = wgpu::BlendFactor::SrcAlpha;
    blend.alpha.operation = wgpu::BlendOperation::Add;
    blend.alpha.srcFactor = wgpu::BlendFactor::Zero;
    blend.alpha.dstFactor = wgpu::BlendFactor::One;
    wgpu::ColorTargetState compositeTarget{};
    compositeTarget.format = colorFormat;
    compositeTarget.blend = &blend;
    compositeTarget.writeMask = wgpu::ColorWriteMask::All;
    wgpu::FragmentState compositeFragment{};
    compositeFragment.module = source;
    compositeFragment.entryPoint = "fs_composite";
    compositeFragment.targetCount = 1;
    compositeFragment.targets = &compositeTarget;
    wgpu::RenderPipelineDescriptor compositeDesc = marchDesc;
    compositeDesc.label = "volume-composite";
    compositeDesc.fragment = &compositeFragment;
    auto composite = finish(compositeDesc, "volume-composite");
    if (!composite) {
        return std::unexpected(composite.error());
    }
    if (!start) {
        marchPipeline = *march;
    }
    compositePipeline = *composite;
    module = source;
    for (SpecialMarch* special : {&plain, &smoke}) { // a reload's are made from the new source when a frame next asks
        special->pipeline = nullptr;
        special->background.reset();
        special->failed = false;
    }
    return {};
}

Result<void> VolumeRenderer::Impl::ensureTarget(std::uint32_t width, std::uint32_t height, float scale) {
    const std::uint32_t hw = scaledOf(width, scale);
    const std::uint32_t hh = scaledOf(height, scale);
    if (half.valid() && half.width() == hw && half.height() == hh) {
        return {};
    }
    gpu::RenderTargetDesc desc{};
    desc.width = hw;
    desc.height = hh;
    desc.colorFormat = colorFormat;
    desc.depthFormat = wgpu::TextureFormat::Undefined;
    desc.extraColorUsage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc;
    desc.label = "volume-half";
    auto made = gpu::RenderTarget::create(context, desc);
    if (!made) {
        return std::unexpected(made.error());
    }
    half = std::move(*made);
    marchGroup = nullptr;
    compositeGroup = nullptr;
    return {};
}

void VolumeRenderer::Impl::rebuildGroups(const wgpu::TextureView& sceneDepth, const wgpu::TextureView& froxel,
                                         const wgpu::TextureView& cloudColour, const wgpu::TextureView& cloudDepth) {
    if (marchGroup && compositeGroup && boundDepth.Get() == sceneDepth.Get() && boundFroxel.Get() == froxel.Get() &&
        boundCloudColour.Get() == cloudColour.Get() && boundCloudDepth.Get() == cloudDepth.Get()) {
        return;
    }
    const auto& device = context.device();
    auto make = [&](const wgpu::TextureView& volumeView, const char* label) {
        std::array<wgpu::BindGroupEntry, 9> entries{};
        entries[0].binding = 1;
        entries[0].buffer = uniforms;
        entries[0].size = sizeof(VolumeUniforms);
        entries[1].binding = 2;
        entries[1].buffer = fieldBlock;
        entries[1].size = FieldUniforms::kBufferSize;
        entries[2].binding = 3;
        entries[2].textureView = sceneDepth;
        entries[3].binding = 4;
        entries[3].textureView = volumeView;
        entries[4].binding = 5;
        entries[4].buffer = this->particleGlow;
        entries[4].size = kParticleGlowBytes;
        entries[5].binding = 6;
        entries[5].textureView = froxel;
        entries[6].binding = 7;
        entries[6].sampler = froxelSampler;
        entries[7].binding = 8;
        entries[7].textureView = cloudColour;
        entries[8].binding = 9;
        entries[8].textureView = cloudDepth;
        wgpu::BindGroupDescriptor desc{};
        desc.label = label;
        desc.layout = volumeLayout;
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        return device.CreateBindGroup(&desc);
    };
    marchGroup = make(placeholderView, "volume-march-group");
    compositeGroup = make(half.colorView(), "volume-composite-group");
    boundDepth = sceneDepth;
    boundFroxel = froxel;
    boundCloudColour = cloudColour;
    boundCloudDepth = cloudDepth;
}

void VolumeRenderer::update(const scene::Scene& scene, const FrameTime& time, std::uint32_t width,
                            std::uint32_t height, const wgpu::TextureView& sceneDepth, const FieldUniforms* fields,
                            std::uint32_t particleGlowSystems, const QualitySettings& quality,
                            const VolumetricLightApply& froxel) {
    Impl& im = *impl_;
    collectTimings();
    im.activeThisFrame = false;
    im.passThisFrame = false;
    im.marchThisFrame = false;
    stats_ = VolumeStats{};
    const scene::Environment& env = scene.environment;
    if (!im.initialised || !enabled(scene) || width == 0 || height == 0) {
        return;
    }
    im.frameWidth = width;
    im.frameHeight = height;
    // ADR-139: the tier decides how finely the volume is sampled; the scene decides what the
    // volume *is*. Both axes are clamped to a usable range here rather than trusted.
    const float resolutionScale = std::clamp(quality.volumeResolutionScale, 0.05f, 1.0f);
    if (auto r = im.ensureTarget(width, height, resolutionScale); !r) {
        log::warn("volumetrics disabled this frame: {}", r.error().message);
        return;
    }
    // ADR-2217: the composite always binds a grid; the placeholder when volumetric lighting is off.
    const bool froxelOn = froxel.active && froxel.integrated != nullptr;
    const wgpu::TextureView froxelView = froxelOn ? froxel.integrated : im.froxelPlaceholderView;
    // ADR-2581: the cloud's result, only when the scene asked the air to respect cloud depth and a cloud was drawn
    const bool cloudAware = froxelOn && froxel.cloudColour != nullptr && froxel.cloudDepth != nullptr;
    im.rebuildGroups(sceneDepth, froxelView, cloudAware ? froxel.cloudColour : im.cloudColourPlaceholderView,
                     cloudAware ? froxel.cloudDepth : im.cloudDepthPlaceholderView);
    // With the grid on, the march runs only for placed media; the environment's air is the grid's.
    const bool march = !marchSkipped_ && (froxelOn ? scene.atmospherics.mediumCount > 0 : true); // ADR-2200

    const float stepScale = std::clamp(quality.volumeStepScale, 0.05f, 4.0f);
    const int scaledSteps =
        std::clamp(static_cast<int>(std::lround(static_cast<float>(env.volumeSteps) * stepScale)), 1, 256);
    // ADR-919: the tier's floor. It raises a count below it and leaves one above it alone, so it
    // changes how finely the ray is sampled and never what the air is; and it says so, once, when
    // it takes effect -- a render's log is where "the final used 12 steps" would otherwise hide.
    const int floorSteps = static_cast<int>(std::min<std::uint32_t>(quality.volumeStepFloor, 256u));
    const int steps = std::max(scaledSteps, floorSteps);
    if (steps != scaledSteps && (im.loggedFloorFrom != scaledSteps || im.loggedFloorTo != steps)) {
        log::info("the tier's floor raised the volumetric march from {} to {} steps a ray", scaledSteps, steps);
        im.loggedFloorFrom = scaledSteps;
        im.loggedFloorTo = steps;
    }
    stats_.authoredSteps = static_cast<std::uint32_t>(scaledSteps);
    const int densitySlot = (fields != nullptr && !env.volumeDensityField.empty())
                                ? fields->slotOf(env.volumeDensityField)
                                : -1;
    const int colorSlot =
        (fields != nullptr && !env.volumeColorField.empty()) ? fields->slotOf(env.volumeColorField) : -1;
    // How far the march goes, and whether it carries the environment's air. Normally both are
    // `volumeMaxDistance` (ADR-573/705). But ADR-705 made 0 mean "no march: the surface pass carries
    // the whole ray", and the march's reach also bounds every placed MEDIUM -- so a tornado or a fog
    // bank added to a surface-only scene was marched for one centimetre and drew nothing, silently.
    // In that case the march carries the media alone, out to the farthest point any of them can
    // reach, and none of the environment's air (which `surfaceFogStart` hands wholly to the surface
    // pass) -- so the environment fog is the same frame with or without a medium in it.
    float marchReach = std::max(env.volumeMaxDistance, 0.01f);
    float environmentDensity = std::max(env.volumeDensity, 0.0f);
    // ADR-2217: and the same when the froxel grid carries the environment's air -- the march keeps the media.
    if ((env.volumeMaxDistance <= 0.0f || froxelOn) && scene.atmospherics.mediumCount > 0) {
        environmentDensity = 0.0f;
        const glm::vec3 eye = scene.camera.position;
        float farthest = 0.01f;
        for (std::size_t slot = 0; slot < scene.atmospherics.mediumCount && slot < world::kMaxMedia; ++slot) {
            const world::MediumSlot& m = scene.atmospherics.media[slot];
            const world::MediumBound b = world::mediumBound(m);
            if (b.radiusXZ < 0.0f) {
                continue;
            }
            const glm::vec3 centre(m.lane[0]);
            const float r = std::max(b.radiusXZ, b.capRadiusXZ);
            const float dy = std::max(std::abs(b.yTop - eye.y), std::abs(b.yBot - eye.y));
            const float dxz = glm::length(glm::vec2(centre.x - eye.x, centre.z - eye.z)) + r;
            farthest = std::max(farthest, std::sqrt(dxz * dxz + dy * dy));
        }
        marchReach = std::min(farthest, 20000.0f);
    }
    VolumeUniforms u{};
    u.params0 = glm::vec4(environmentDensity, env.fogHeight, std::max(env.fogHeightFalloff, 0.0f),
                          std::max(env.volumeScattering, 0.0f));
    u.params1 = glm::vec4(std::max(env.volumeAbsorption, 0.0f), env.volumeAnisotropy,
                          std::max(env.volumeEmission, 0.0f), marchReach);
    u.noiseParams = glm::vec4(env.volumeNoiseAmount, env.volumeNoiseScale, env.volumeNoiseSpeed,
                              static_cast<float>(time.renderTime));
    u.info = glm::vec4(static_cast<float>(steps), static_cast<float>(densitySlot), static_cast<float>(colorSlot),
                       static_cast<float>(time.frameNonce() % 4096u));
    u.sizes = glm::vec4(static_cast<float>(im.half.width()), static_cast<float>(im.half.height()),
                        static_cast<float>(width), static_cast<float>(height));
    // ADR-461: `.z` is the march's start jitter, 0..1. Carried in a slot that was already
    // there and zero rather than growing `VolumeUniforms`, which has a `sizeof` assertion on it.
    u.depthParams = glm::vec4(scene.camera.nearPlane, scene.camera.farPlane,
                              std::clamp(scene.environment.volumeJitter, 0.0f, 1.0f), 0.0f);
    u.fogColor = glm::vec4(env.fogColor, 0.0f);
    // ADR-568 (§7): the height layer's shape. Clamped here, for the reason the surface path is --
    // both ends of both controls are meaningful and outside them the profile stops being one.
    // ADR-715: z is the ground follow, 0 without a terrain -- the same rule `frame.fogShape.z`
    // follows, so the march and the surface fog take the ground branch together or not at all.
    u.heightFog = glm::vec4(std::clamp(env.fogUpperDensity, 0.0f, 1.0f),
                            std::clamp(env.fogHeightCurve, 0.0f, 1.0f),
                            scene.terrainGround.valid() ? std::clamp(env.fogGroundFollow, 0.0f, 1.0f) : 0.0f,
                            std::clamp(env.horizonDensity, 0.0f, scene::kHorizonDensityMax));
    // ADR-570 (§20/§22). The step count is NOT scaled by the quality tier's `volumeStepScale`, and
    // that is deliberate: ADR-035's rule lets a tier scale "sample counts, resolutions and history
    // lengths", and this is a sample count -- but it is also the difference between a fog bank
    // that is lit from a direction and one that is not, which is a property of the LOOK. A tier
    // that silently flattened the lighting would be changing the picture rather than its fidelity.
    // If the cost needs a tier, it should be a tier that turns it off and says so.
    u.selfShadow = glm::vec4(static_cast<float>(std::clamp(env.volumeShadowSteps, 0, 16)),
                             std::max(env.volumeShadowStrength, 0.0f), 0.0f, 0.0f);
    if (froxelOn) { // ADR-2217; zero otherwise, which `fs_composite` reads as "the composite it always was"
        u.froxel = glm::vec4(1.0f, froxel.nearDepth, froxel.logRatio, froxel.distance);
        u.froxelGrid = glm::vec4(static_cast<float>(froxel.slices), march ? 1.0f : 0.0f, cloudAware ? 1.0f : 0.0f, 0.0f);
    }
    // ADR-040: the march reads this many entries from the particle glow table.
    const std::uint32_t glowSystems = std::min(particleGlowSystems, kMaxParticleGlowSystems);
    u.glow = glm::vec4(static_cast<float>(glowSystems),
                       std::max(scene.environment.volumeLocalLights, 0.0f), 0.0f, 0.0f);
    // ADR-562: the media, copied straight in. There is no assembly here any more -- each kind's
    // `packMedium` produced these lanes in `buildAtmosphericFrame`, so this site cannot disagree
    // with the field the CPU sampler and the shader share. That was the point: ADR-401 found
    // `packVortex` with one caller because this file kept its own copy of the clamps, ADR-561 found
    // the conversion in the same place, and ADR-562 found a third copy in `engine.cpp` that had
    // fallen seven members behind. Copying opaque lanes is the shape that cannot rot.
    //
    // Slots past `mediumCount` stay zero, and lane 0's `.w` (the radius) at zero is the per-slot
    // gate the march tests, so an unused slot costs one comparison.
    std::uint32_t placedShaded = 0;
    {
        // ADR-3176: how many steps the shadow march takes through a placed volume, when any volume shades itself.
        float volumeShadowSteps = 0.0f;
        // ADR-3191: which volumes shade themselves this frame. Over the tier's cap the nearest to the camera keep it
        // and the rest draw unshadowed; said once per change, never per frame.
        std::vector<glm::vec3> centres;
        std::vector<bool> wants;
        for (std::size_t slot = 0; slot < world::kMaxMedia && slot < scene.atmospherics.mediumCount; ++slot) {
            const auto& m = scene.atmospherics.media[slot];
            const bool isVolume = m.kind == static_cast<std::uint32_t>(world::EffectKind::Volume);
            centres.emplace_back(m.lane[0].x, m.lane[0].y, m.lane[0].z);
            wants.push_back(isVolume && m.lane[4].z > 0.0f && quality.volumeShadowSteps > 0);
        }
        const std::vector<bool> shaded = chooseShadowedVolumes(centres, wants, scene.camera.position,
                                                               quality.volumeShadowedMax);
        placedShaded = static_cast<std::uint32_t>(std::count(shaded.begin(), shaded.end(), true));
        const auto wantedCount = static_cast<std::uint32_t>(std::count(wants.begin(), wants.end(), true));
        if (wantedCount > std::count(shaded.begin(), shaded.end(), true)) {
            if (im.loggedShadowCap != wantedCount) {
                im.loggedShadowCap = wantedCount;
                log::info("{} placed volumes shade themselves; this tier shades the {} nearest the camera and draws "
                          "the rest unshadowed", wantedCount, quality.volumeShadowedMax);
            }
        } else {
            im.loggedShadowCap = 0;
        }
        for (std::size_t slot = 0; slot < world::kMaxMedia; ++slot) {
            const bool live = slot < scene.atmospherics.mediumCount;
            for (std::size_t lane = 0; lane < world::kMediumLanes; ++lane) {
                u.media[slot * world::kMediumLanes + lane] =
                    live ? scene.atmospherics.media[slot].lane[lane] : glm::vec4(0.0f);
            }
            if (live && scene.atmospherics.media[slot].kind == static_cast<std::uint32_t>(world::EffectKind::Volume)) {
                // The grid names are the scene's; their slots are this frame's. A name that is not an enabled grid
                // field leaves the slot at -1 and the volume draws nothing -- said once, never silently.
                glm::vec4& l4 = u.media[slot * world::kMediumLanes + 4];
                const world::MediumSource& names = scene.atmospherics.mediaSource[slot];
                const auto resolve = [&](const char* name, const char* what) {
                    if (name[0] == '\0') {
                        return -1;
                    }
                    const int found = fields != nullptr ? fields->slotOf(name) : -1;
                    if (found < 0 && im.warnedVolumeNames.insert(std::string(what) + ":" + name).second) {
                        log::warn("a placed volume's {} '{}' is not an enabled field of the scene; the volume draws "
                                  "nothing for it", what, name);
                    }
                    return found;
                };
                l4.x = static_cast<float>(resolve(names.grid, "grid"));
                l4.y = static_cast<float>(resolve(names.temperature, "temperature grid"));
                if (slot < shaded.size() && shaded[slot]) {
                    volumeShadowSteps = static_cast<float>(std::min(quality.volumeShadowSteps, 16u));
                } else {
                    l4.z = 0.0f;
                }
            }
        }
        u.mediaInfo = glm::vec4(static_cast<float>(scene.atmospherics.mediumCount), volumeShadowSteps, 0.0f, 0.0f);
    }
    gpu::writeBuffer(im.context.queue(), im.uniforms, 0, &u, sizeof(u));

    im.activeThisFrame = true;
    im.marchThisFrame = march;
    im.marchKind = VolumeMarch::General;
    if (march && quality.volumeSpecialised) { // ADR-3383, ADR-3384
        const VolumeMarch wanted = volumeMarchFor(scene.atmospherics, static_cast<int>(u.selfShadow.x),
                                                  u.selfShadow.y, u.mediaInfo.y);
        if (wanted != VolumeMarch::General && im.ensureMarch(wanted == VolumeMarch::Plain ? im.plain : im.smoke)) {
            im.marchKind = wanted;
        }
    }
    stats_.plainMarch = im.marchKind == VolumeMarch::Plain;
    stats_.smokeMarch = im.marchKind == VolumeMarch::Smoke;
    stats_.steps = march ? static_cast<std::uint32_t>(steps) : 0u;
    stats_.glowSystems = glowSystems;
    // ADR-578 (§39): the two numbers that decide this pass's cost and were not in any record.
    stats_.media = static_cast<std::uint32_t>(scene.atmospherics.mediumCount);
    stats_.mediaDropped = scene.atmospherics.mediaDropped;
    stats_.shadowSteps = static_cast<std::uint32_t>(std::clamp(env.volumeShadowSteps, 0, 16));
    stats_.placedShadowSteps = static_cast<std::uint32_t>(u.mediaInfo.y);
    stats_.placedShaded = placedShaded;
    stats_.halfResolution = im.half.width() < width || im.half.height() < height;
    stats_.resolutionScale = resolutionScale;
    stats_.marchWidth = im.half.width();
    stats_.marchHeight = im.half.height();
    stats_.volumeMs = im.lastMs;
}

void VolumeRenderer::encode(wgpu::CommandEncoder& encoder, const wgpu::TextureView& color,
                            const wgpu::BindGroup& frameBindGroup) {
    Impl& im = *impl_;
    if (!im.activeThisFrame) {
        return;
    }
    if (im.marchThisFrame) {
        wgpu::RenderPassColorAttachment attachment{};
        attachment.view = im.half.colorView();
        attachment.loadOp = wgpu::LoadOp::Clear;
        attachment.storeOp = wgpu::StoreOp::Store;
        attachment.clearValue = {0.0, 0.0, 0.0, 1.0};
        wgpu::RenderPassDescriptor desc{};
        desc.label = "volume-march-pass";
        desc.colorAttachmentCount = 1;
        desc.colorAttachments = &attachment;
        // ADR-140: the two passes carry two labels. `FrameTimeline::msForPrefix("volume")` still
        // sums them, so every existing whole-volume reader is unchanged, but the march and the
        // composite can now be read apart -- which is the only way to tell what the resolution
        // scale of ADR-139 actually buys, since it moves one of them and not the other.
        desc.timestampWrites =
            im.timeline != nullptr ? im.timeline->mark("volume.march", gpu::FrameTimeline::PassKind::Render)
                                   : nullptr;
        gpu::encodePass(im.timeline, encoder, desc, im.half.width(), im.half.height(), [&](wgpu::RenderPassEncoder& pass, bool) {
            pass.SetPipeline(im.marchKind == VolumeMarch::Plain   ? im.plain.pipeline
                             : im.marchKind == VolumeMarch::Smoke ? im.smoke.pipeline
                                                                  : im.marchPipeline);
            pass.SetBindGroup(0, frameBindGroup);
            pass.SetBindGroup(1, im.marchGroup);
            pass.Draw(3);
        }, gpu::RowCost::March);
    }
    {
        wgpu::RenderPassColorAttachment attachment{};
        attachment.view = color;
        attachment.loadOp = wgpu::LoadOp::Load;
        attachment.storeOp = wgpu::StoreOp::Store;
        wgpu::RenderPassDescriptor desc{};
        desc.label = "volume-composite-pass";
        desc.colorAttachmentCount = 1;
        desc.colorAttachments = &attachment;
        desc.timestampWrites =
            im.timeline != nullptr ? im.timeline->mark("volume.composite", gpu::FrameTimeline::PassKind::Render)
                                   : nullptr;
        gpu::encodePass(im.timeline, encoder, desc, im.frameWidth, im.frameHeight, [&](wgpu::RenderPassEncoder& pass, bool) {
            pass.SetPipeline(im.compositePipeline);
            pass.SetBindGroup(0, frameBindGroup);
            pass.SetBindGroup(1, im.compositeGroup);
            pass.Draw(3);
        }, gpu::RowCost::Even);
    }
    im.passThisFrame = true;
    stats_.volumeMs = im.lastMs;
    stats_.marchMs = im.lastMarchMs;
    stats_.compositeMs = im.lastCompositeMs;
}

void VolumeRenderer::setDeferredPipelines(bool on) { impl_->deferPipelines = on; }

std::size_t VolumeRenderer::pendingPipelines() const {
    std::size_t pending = 0;
    for (const Impl::SpecialMarch* special : {&impl_->plain, &impl_->smoke}) {
        pending += special->background && !special->background->done ? 1u : 0u;
    }
    return pending;
}

void VolumeRenderer::retainOnDemandPipelines() {
    for (Impl::SpecialMarch* special : {&impl_->plain, &impl_->smoke}) {
        if (special->background && special->background->done) {
            static_cast<void>(impl_->ensureMarch(*special));
        }
        impl_->keepMarch(*special);
    }
}

void VolumeRenderer::setTimeline(gpu::FrameTimeline* timeline) { impl_->timeline = timeline; }

void VolumeRenderer::collectTimings() {
    Impl& im = *impl_;
    if (im.timeline != nullptr) {
        // ADR-140. The prefix keeps the whole-volume number exactly what it was; the two labels
        // are read separately beside it.
        const double ms = im.timeline->msForPrefix("volume");
        if (ms >= 0.0) {
            im.lastMs = ms;
        }
        const double march = im.timeline->msFor("volume.march");
        if (march >= 0.0) {
            im.lastMarchMs = march;
        }
        const double composite = im.timeline->msFor("volume.composite");
        if (composite >= 0.0) {
            im.lastCompositeMs = composite;
        }
    }
    stats_.volumeMs = im.passThisFrame ? im.lastMs : -1.0;
    stats_.marchMs = im.passThisFrame ? im.lastMarchMs : -1.0;
    stats_.compositeMs = im.passThisFrame ? im.lastCompositeMs : -1.0;
}

} // namespace avgen::rendering
