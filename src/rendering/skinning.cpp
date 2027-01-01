#include "rendering/skinning.hpp"
#include "rendering/lit_features.hpp"
#include "gpu/resource_stats.hpp"
#include "gpu/frame_input_hash.hpp"

#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_targets.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <span>

namespace avgen::rendering {

namespace {

// The dynamic-offset alignment WebGPU guarantees for uniform and storage buffers. A slice is
// rounded up to it so both offsets in a skinned bind group stay legal.
constexpr std::uint32_t kOffsetAlignment = 256;
constexpr std::uint32_t kMatrixBytes = 64;
// A ceiling on how many rigs a frame may draw. Beyond it the extra rigs simply do not get a
// palette, and their entities render in the bind pose rather than the frame failing.
// ADR-2116: 64 -> 1024. At 64 a crowd's 65th character stood in the bind pose (Neon Dreams' 500-alien
// probe: 436 T-poses); a slice is 11.5 KB for the 90-joint alien, so 1024 of them is 11.8 MB.
constexpr std::uint32_t kMaxRigs = 1024;

std::uint32_t alignUp(std::uint32_t value, std::uint32_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

bool finitePalette(const std::vector<glm::mat4>& palette) {
    for (const glm::mat4& matrix : palette) {
        for (int column = 0; column < 4; ++column) {
            for (int row = 0; row < 4; ++row) {
                if (!std::isfinite(matrix[column][row])) {
                    return false;
                }
            }
        }
    }
    return true;
}

// The skinned vertex layout: the scene's own Vertex in slot 0, exactly as the static pipelines
// take it, and the influence stream in slot 1.
struct SkinnedVertexLayout {
    std::array<wgpu::VertexAttribute, 3> base{};
    std::array<wgpu::VertexAttribute, 2> influence{};
    std::array<wgpu::VertexBufferLayout, 2> layouts{};
    SkinnedVertexLayout() {
        base[0].format = wgpu::VertexFormat::Float32x3;
        base[0].offset = offsetof(scene::Vertex, position);
        base[0].shaderLocation = 0;
        base[1].format = wgpu::VertexFormat::Float32x3;
        base[1].offset = offsetof(scene::Vertex, normal);
        base[1].shaderLocation = 1;
        base[2].format = wgpu::VertexFormat::Float32x2;
        base[2].offset = offsetof(scene::Vertex, uv);
        base[2].shaderLocation = 2;
        influence[0].format = wgpu::VertexFormat::Uint16x4;
        influence[0].offset = offsetof(scene::SkinInfluence, joints);
        influence[0].shaderLocation = 3;
        influence[1].format = wgpu::VertexFormat::Float32x4;
        influence[1].offset = offsetof(scene::SkinInfluence, weights);
        influence[1].shaderLocation = 4;
        layouts[0].arrayStride = sizeof(scene::Vertex);
        layouts[0].stepMode = wgpu::VertexStepMode::Vertex;
        layouts[0].attributeCount = base.size();
        layouts[0].attributes = base.data();
        layouts[1].arrayStride = sizeof(scene::SkinInfluence);
        layouts[1].stepMode = wgpu::VertexStepMode::Vertex;
        layouts[1].attributeCount = influence.size();
        layouts[1].attributes = influence.data();
    }
};
static_assert(sizeof(scene::SkinInfluence) == 24);

} // namespace

SkinningRenderer::SkinningRenderer(gpu::Context& context, gpu::ShaderLibrary& shaders)
    : context_(context)
    , shaders_(shaders) {}

Result<void> SkinningRenderer::init(const wgpu::BindGroupLayout& frameLayout,
                                    const wgpu::BindGroupLayout& materialLayout,
                                    const wgpu::BindGroupLayout& iblLayout, const wgpu::Buffer& objectUniforms,
                                    std::uint64_t objectSize, const wgpu::Buffer& entityFx,
                                    std::uint64_t entityFxSize, wgpu::TextureFormat colorFormat,
                                    wgpu::TextureFormat depthFormat) {
    objectUniforms_ = objectUniforms;
    objectSize_ = objectSize;
    entityFx_ = entityFx;
    entityFxSize_ = entityFxSize;
    colorFormat_ = colorFormat;
    depthFormat_ = depthFormat;
    const auto& device = context_.device();

    std::array<wgpu::BindGroupLayoutEntry, 4> entries{};
    entries[0].binding = 0;
    entries[0].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
    entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
    entries[0].buffer.hasDynamicOffset = true;
    entries[0].buffer.minBindingSize = objectSize;
    entries[1].binding = 1;
    entries[1].visibility = wgpu::ShaderStage::Vertex;
    entries[1].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
    entries[1].buffer.hasDynamicOffset = true;
    entries[1].buffer.minBindingSize = kMatrixBytes;
    // ADR-703: the per-entity effect records, at the binding the static entity layout gives them.
    entries[2].binding = 2;
    entries[2].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
    entries[2].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
    entries[2].buffer.minBindingSize = 256;
    // Morph targets: every morphing mesh's offsets (vec4 pairs), read by `morphVertex`.
    entries[3].binding = 3;
    entries[3].visibility = wgpu::ShaderStage::Vertex;
    entries[3].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
    entries[3].buffer.minBindingSize = 32;
    wgpu::BindGroupLayoutDescriptor layoutDesc{};
    layoutDesc.label = "skinned-object-layout";
    layoutDesc.entryCount = entries.size();
    layoutDesc.entries = entries.data();
    objectLayout_ = device.CreateBindGroupLayout(&layoutDesc);

    const std::array<wgpu::BindGroupLayout, 4> groups = {frameLayout, objectLayout_, materialLayout, iblLayout};
    wgpu::PipelineLayoutDescriptor pipelineDesc{};
    pipelineDesc.label = "skinned-pipeline-layout";
    pipelineDesc.bindGroupLayoutCount = groups.size();
    pipelineDesc.bindGroupLayouts = groups.data();
    pipelineLayout_ = device.CreatePipelineLayout(&pipelineDesc);

    auto module = shaders_.load("pbr_skinned.wgsl");
    if (!module) {
        return std::unexpected(module.error());
    }
    module_ = *module;
    if (auto r = createPipelines(module_); !r) {
        return r;
    }
    // A two-vec4 morph buffer and a one-slice joint buffer, so the bind group exists before any morph or rig does;
    // update() grows both.
    {
        wgpu::BufferDescriptor desc{};
        desc.label = "morph-offsets";
        desc.size = 32;
        desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        morphBuffer_ = context_.device().CreateBuffer(&desc);
        morphBufferBytes_ = desc.size;
        const std::array<float, 8> zero{};
        gpu::writeBuffer(context_.queue(), morphBuffer_, 0, zero.data(), sizeof(zero));
    }
    ensureBuffer(kOffsetAlignment, 1);
    ready_ = true;
    return {};
}

Result<void> SkinningRenderer::reload() {
    auto module = shaders_.load("pbr_skinned.wgsl");
    if (!module) {
        return std::unexpected(module.error());
    }
    const wgpu::RenderPipeline previousCull = opaqueCull_;
    const wgpu::RenderPipeline previousNoCull = opaqueNoCull_;
    const wgpu::RenderPipeline previousBlend = blend_;
    const wgpu::RenderPipeline previousDepth = depthOnly_;
    if (auto r = createPipelines(*module); !r) {
        opaqueCull_ = previousCull;
        opaqueNoCull_ = previousNoCull;
        blend_ = previousBlend;
        depthOnly_ = previousDepth;
        return r;
    }
    module_ = *module;
    if (compiled_) {
        compiled_->reset(); // ADR-1812: rebuilt from the reloaded source on the next frame
    }
    return {};
}

void SkinningRenderer::describePipeline(const wgpu::ShaderModule& module, const char* label, bool isBlend,
                                        bool doubleSided, bool depthOnly,
                                        const std::function<void(const wgpu::RenderPipelineDescriptor&)>& use,
                                        bool writeNormal, std::uint32_t litFeatures, bool everyFragment) {
    SkinnedVertexLayout vertex;
    wgpu::BlendState blend{};
    blend.color.operation = wgpu::BlendOperation::Add;
    blend.color.srcFactor = wgpu::BlendFactor::SrcAlpha;
    blend.color.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
    blend.alpha.operation = wgpu::BlendOperation::Add;
    blend.alpha.srcFactor = wgpu::BlendFactor::One;
    blend.alpha.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
    std::array<wgpu::ColorTargetState, kSceneTargetCount> colorTargets{};
    fillSceneTargets(colorTargets, colorFormat_, isBlend ? &blend : nullptr,
                     isBlend ? wgpu::ColorWriteMask::None : wgpu::ColorWriteMask::All);
    wgpu::FragmentState fragment{};
    fragment.module = module;
    fragment.entryPoint = writeNormal ? "fs_depth_normal" : depthOnly ? "fs_depth" : "fs_main";
    wgpu::ColorTargetState normalTarget{}; // ADR-1813
    normalTarget.format = wgpu::TextureFormat::RGBA16Float;
    normalTarget.writeMask = wgpu::ColorWriteMask::All;
    fragment.targetCount = writeNormal ? 1 : depthOnly ? 0 : kSceneTargetCount;
    fragment.targets = writeNormal ? &normalTarget : depthOnly ? nullptr : colorTargets.data();
    std::vector<wgpu::ConstantEntry> constants; // ADR-1815: a specialised lit variant's closed features
    if (!depthOnly) {
        appendLitFeatureConstants(litFeatures, constants);
    }
    if (everyFragment) {
        constants.push_back({nullptr, "DEPTH_DITHER", 0.0}); // ADR-3446
    }
    fragment.constantCount = constants.size();
    fragment.constants = constants.empty() ? nullptr : constants.data();
    wgpu::DepthStencilState depth{};
    depth.format = depthFormat_;
    depth.depthWriteEnabled = isBlend ? wgpu::OptionalBool::False : wgpu::OptionalBool::True;
    depth.depthCompare = (isBlend || depthOnly) ? wgpu::CompareFunction::Less : wgpu::CompareFunction::LessEqual;
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = label;
    desc.layout = pipelineLayout_;
    desc.vertex.module = module;
    desc.vertex.entryPoint = "vs_skinned";
    desc.vertex.bufferCount = vertex.layouts.size();
    desc.vertex.buffers = vertex.layouts.data();
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.frontFace = wgpu::FrontFace::CCW;
    desc.primitive.cullMode = (!isBlend && !doubleSided) ? wgpu::CullMode::Back : wgpu::CullMode::None;
    desc.depthStencil = &depth;
    // Apple TBDR: every pass in this renderer is single-sampled.
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    use(desc);
}

Result<void> SkinningRenderer::createPipelines(const wgpu::ShaderModule& module) {
    const auto make = [&](const char* label, bool isBlend, bool doubleSided, bool depthOnly,
                          bool writeNormal = false, bool everyFragment = false) -> Result<wgpu::RenderPipeline> {
        wgpu::RenderPipeline pipeline;
        std::string error;
        describePipeline(module, label, isBlend, doubleSided, depthOnly, [&](const wgpu::RenderPipelineDescriptor& desc) {
            context_.device().PushErrorScope(wgpu::ErrorFilter::Validation);
            pipeline = gpu::createRenderPipeline(context_.device(), &desc);
            auto future = context_.device().PopErrorScope(
                wgpu::CallbackMode::WaitAnyOnly,
                [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView msg) {
                    if (type != wgpu::ErrorType::NoError) {
                        error = gpu::Context::toString(msg);
                    }
                });
            context_.waitFor(future);
        }, writeNormal, 0x3FFu, everyFragment);
        if (!error.empty() || !pipeline) {
            return fail("pipeline '{}' creation failed: {}", label, error);
        }
        return pipeline;
    };

    auto a = make("pbr-skinned-opaque", false, false, false);
    if (!a) return std::unexpected(a.error());
    auto b = make("pbr-skinned-opaque-twosided", false, true, false);
    if (!b) return std::unexpected(b.error());
    auto c = make("pbr-skinned-blend", true, false, false);
    if (!c) return std::unexpected(c.error());
    auto d = make("pbr-skinned-depth", false, true, true);
    if (!d) return std::unexpected(d.error());
    auto e = make("pbr-skinned-depth-normal", false, true, true, true); // ADR-1813
    if (!e) return std::unexpected(e.error());
    // ADR-3365: the prepass of a single-sided rig
    auto f = make("pbr-skinned-depth-cull", false, false, true);
    if (!f) return std::unexpected(f.error());
    auto g = make("pbr-skinned-depth-normal-cull", false, false, true, true);
    if (!g) return std::unexpected(g.error());
    auto h = make("pbr-skinned-depth-see", false, true, true, false, true); // ADR-3446
    if (!h) return std::unexpected(h.error());
    depthSee_ = *h;
    depthNormal_ = *e;
    depthCull_ = *f;
    depthNormalCull_ = *g;
    opaqueCull_ = *a;
    opaqueNoCull_ = *b;
    blend_ = *c;
    depthOnly_ = *d;
    return {};
}

wgpu::RenderPipeline SkinningRenderer::litPipeline(bool blend, bool doubleSided) const {
    const std::size_t which = blend ? 2u : doubleSided ? 1u : 0u;
    if (compiled_) {
        if (wgpu::RenderPipeline p = compiled_->pipeline(which)) {
            return p; // ADR-1812
        }
    }
    if (blend) {
        return blend_;
    }
    return doubleSided ? opaqueNoCull_ : opaqueCull_;
}

void SkinningRenderer::setCompiledMaterials(CompiledMaterialsMode mode) {
    if (!compiled_) {
        compiled_ = std::make_unique<CompiledMaterialVariants>(
            context_, shaders_, "pbr_skinned.wgsl", "skinned",
            [this](const wgpu::ShaderModule& module, std::span<const scene::MaterialProgramGpu>, std::uint32_t features,
                   const CompiledMaterialVariants::Start& start) {
                describePipeline(module, "pbr-skinned-opaque-compiled", false, false, false, start, false, features);
                describePipeline(module, "pbr-skinned-opaque-twosided-compiled", false, true, false, start, false,
                                 features);
                describePipeline(module, "pbr-skinned-blend-compiled", true, false, false, start, false, features);
                return true;
            });
    }
    compiled_->setMode(mode);
}

void SkinningRenderer::noteMaterialPrograms(std::span<const scene::MaterialProgramGpu> programs,
                                            std::uint32_t litFeatures) {
    // Only a scene with a rig pays for the skinned variant's compile.
    if (compiled_ && ready_ && stats_.rigs > 0) {
        compiled_->note(programs, litFeatures);
    }
}

std::size_t SkinningRenderer::compiledMaterialsPending() const {
    return compiled_ ? compiled_->pendingCompiles() : 0;
}

void SkinningRenderer::setCompiledMaterialsSuppressed(bool suppressed) {
    if (compiled_) {
        compiled_->setSuppressed(suppressed);
    }
}

void SkinningRenderer::waitForCompiledMaterials() {
    if (compiled_) {
        compiled_->waitUntilReady();
    }
}

void SkinningRenderer::rebuildObjectGroup() {
    if (!objectUniforms_ || !jointBuffer_ || !entityFx_ || !morphBuffer_) {
        return;
    }
    std::array<wgpu::BindGroupEntry, 4> entries{};
    entries[0].binding = 0;
    entries[0].buffer = objectUniforms_;
    entries[0].size = objectSize_;
    entries[1].binding = 1;
    entries[1].buffer = jointBuffer_;
    // An explicit size, not WHOLE_SIZE: a dynamic offset is added to the bound range, so a
    // whole-buffer binding would run off the end the moment the offset was non-zero.
    entries[1].size = sliceBytes_;
    entries[2].binding = 2;
    entries[2].buffer = entityFx_;
    entries[2].size = entityFxSize_;
    entries[3].binding = 3;
    entries[3].buffer = morphBuffer_;
    entries[3].size = morphBufferBytes_;
    wgpu::BindGroupDescriptor groupDesc{};
    groupDesc.label = "skinned-object-bind-group";
    groupDesc.layout = objectLayout_;
    groupDesc.entryCount = entries.size();
    groupDesc.entries = entries.data();
    objectGroup_ = context_.device().CreateBindGroup(&groupDesc);
}

void SkinningRenderer::setObjectBuffer(const wgpu::Buffer& objectUniforms, std::uint64_t objectSize,
                                       const wgpu::Buffer& entityFx, std::uint64_t entityFxSize) {
    if (objectUniforms_.Get() == objectUniforms.Get() && objectSize_ == objectSize &&
        entityFx_.Get() == entityFx.Get() && entityFxSize_ == entityFxSize) {
        return;
    }
    objectUniforms_ = objectUniforms;
    objectSize_ = objectSize;
    entityFx_ = entityFx;
    entityFxSize_ = entityFxSize;
    rebuildObjectGroup();
}

void SkinningRenderer::ensureBuffer(std::uint32_t sliceBytes, std::uint32_t rigCount) {
    if (jointBuffer_ && sliceBytes == sliceBytes_ && rigCount == sliceCount_) {
        return;
    }
    sliceBytes_ = sliceBytes;
    sliceCount_ = rigCount;
    wgpu::BufferDescriptor desc{};
    desc.label = "joint-matrices";
    desc.size = static_cast<std::uint64_t>(sliceBytes) * rigCount;
    desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
    jointBuffer_ = context_.device().CreateBuffer(&desc);
    rebuildObjectGroup();
    // A sentinel no palette version can hold, so the first frame after a (re)build always uploads:
    // a fresh rig sits at version 0, and "0 == 0, already there" is how a palette silently never
    // reaches the GPU.
    uploadedVersions_.assign(rigCount, ~0ULL);
    staging_.assign(static_cast<std::size_t>(sliceBytes) * rigCount, 0);
}

void SkinningRenderer::update(const scene::Scene& scene) {
    // Frozen: the slices keep pointing at the palettes already on the GPU and nothing is written,
    // so every skinned character holds the pose it had. Guarded on the scene, because a freeze must
    // not outlive the rigs it was holding -- a slice into another scene's palettes is not a frozen
    // character, it is a wrong one. The counters keep their last values rather than going to zero,
    // or the panel would read "no rigs" with a frozen character plainly on screen.
    // ADR-1394: "the same scene" is the same address AND the same identity. A project opened after another builds
    // its scene where the last one lived, its rigs start their palette versions at the same small numbers, and on
    // the address alone every rig whose version happened to match kept the PREVIOUS project's palette on the GPU:
    // the alien project opened after the Character Animation Lab drew its aliens in the lab's poses (9,787 pixels,
    // tests/rendering/test_project_switch_gpu.cpp) while the engine's own poses were identical to a fresh load.
    const bool sameScene = scene_ == &scene && sceneIdentity_ == scene.identity;
    if (frozen_ && sameScene && !slices_.empty()) {
        stats_.uploadBytes = 0;
        return;
    }
    const bool sceneChanged = !sameScene;
    scene_ = &scene;
    sceneIdentity_ = scene.identity;
    uploadMorphTargets(scene);
    stats_.rigs = 0;
    stats_.joints = 0;
    stats_.uploadBytes = 0;
    stats_.sharedSlices = 0;
    slices_.assign(scene.rigs.size(), Slice{});
    if (scene.rigs.empty()) {
        return;
    }
    const auto rigCount = static_cast<std::uint32_t>(std::min<std::size_t>(scene.rigs.size(), kMaxRigs));
    // A slice holds two palettes, then two active-target records per morph run (sliceMatrices).
    const auto sliceMatrices = [](const scene::SkinnedRig& rig) {
        return static_cast<std::uint32_t>(rig.palette.size() * 2 +
                                          rig.skeleton.morphRuns.size() * kMorphRecordMatrices);
    };
    std::uint32_t maxJoints = 0;
    std::uint32_t maxMatrices = 0;
    for (std::uint32_t i = 0; i < rigCount; ++i) {
        if (finitePalette(scene.rigs[i].palette) && finitePalette(scene.rigs[i].previousPalette)) {
            maxJoints = std::max(maxJoints, static_cast<std::uint32_t>(scene.rigs[i].palette.size()));
            maxMatrices = std::max(maxMatrices, sliceMatrices(scene.rigs[i]));
        }
    }
    if (maxJoints == 0) {
        return;
    }
    if (scene.rigs.size() > kMaxRigs) {
        log::warn("{} skinned rigs in the scene; only the first {} get a joint palette",
                  scene.rigs.size(), kMaxRigs);
    }
    // Two palettes per rig -- this frame's and the one it was drawn with last -- in one slice.
    const std::uint32_t sliceBytes = alignUp(maxMatrices * kMatrixBytes, kOffsetAlignment);
    const bool rebuilt = !jointBuffer_ || sliceBytes != sliceBytes_ || rigCount != sliceCount_;
    ensureBuffer(sliceBytes, rigCount);

    std::uint32_t lo = sliceBytes * rigCount;
    std::uint32_t hi = 0;
    for (std::uint32_t i = 0; i < rigCount; ++i) {
        const scene::SkinnedRig& rig = scene.rigs[i];
        const auto joints = static_cast<std::uint32_t>(rig.palette.size());
        if (joints == 0 || !finitePalette(rig.palette) || !finitePalette(rig.previousPalette)) {
            if (joints > 0 && (!finitePalette(rig.palette) || !finitePalette(rig.previousPalette))) {
                log::warn("skinned rig '{}' has a non-finite joint palette; skipping GPU upload", rig.name);
            }
            continue;
        }
        // ADR-2116: a rig that adopted an earlier rig's pose (a crowd on one clip, in phase) and was
        // drawn with the same palette last frame too reads that rig's slice; nothing is uploaded.
        if (rig.sharedFrom >= 0 && static_cast<std::uint32_t>(rig.sharedFrom) < i) {
            const scene::SkinnedRig& src = scene.rigs[static_cast<std::size_t>(rig.sharedFrom)];
            const Slice shared = slices_[static_cast<std::size_t>(rig.sharedFrom)];
            if (shared.valid() && shared.jointCount == joints && src.palette.size() == joints &&
                src.previousPalette.size() == joints && rig.previousPalette.size() == joints &&
                std::memcmp(src.palette.data(), rig.palette.data(), joints * kMatrixBytes) == 0 &&
                std::memcmp(src.previousPalette.data(), rig.previousPalette.data(), joints * kMatrixBytes) == 0 &&
                src.pose.weights == rig.pose.weights && src.previousWeights == rig.previousWeights &&
                src.skeleton.morphRuns == rig.skeleton.morphRuns) {
                slices_[i] = shared;
                ++stats_.rigs;
                ++stats_.sharedSlices;
                uploadedVersions_[i] = ~0ULL; // its own slot is stale: re-upload if it stops sharing
                continue;
            }
        }
        slices_[i] = Slice{.offset = sliceBytes * i, .jointCount = joints};
        ++stats_.rigs;
        if (!sceneChanged && !rebuilt && uploadedVersions_[i] == rig.paletteVersion &&
            rig.previousPalette.size() == joints) {
            // A rig that did not re-pose is already on the GPU with prev == current, which is
            // exactly what a still character should report to the velocity target.
            continue;
        }
        std::uint8_t* dst = staging_.data() + static_cast<std::size_t>(sliceBytes) * i;
        std::memcpy(dst, rig.palette.data(), static_cast<std::size_t>(joints) * kMatrixBytes);
        const auto* previous = rig.previousPalette.size() == joints ? rig.previousPalette.data()
                                                                    : rig.palette.data();
        std::memcpy(dst + static_cast<std::size_t>(joints) * kMatrixBytes, previous,
                    static_cast<std::size_t>(joints) * kMatrixBytes);
        // Each morph run's active targets, this frame's and last frame's: up to eight (target, weight) pairs in a
        // mat4, the largest |weight| first and unused pairs zero (the vertex stage stops at the first zero weight).
        const std::vector<float>& weightsNow = rig.pose.weights;
        const std::vector<float>& weightsBefore =
            rig.previousWeights.size() == weightsNow.size() ? rig.previousWeights : weightsNow;
        std::uint8_t* records = dst + static_cast<std::size_t>(joints) * 2 * kMatrixBytes;
        for (const glm::uvec2& run : rig.skeleton.morphRuns) {
            for (int half = 0; half < 2; ++half) {
                const std::vector<float>& w = half == 0 ? weightsNow : weightsBefore;
                std::array<float, 16> record{};
                if (std::size_t{run.x} + run.y <= w.size()) {
                    std::array<scene::ActiveMorph, scene::kMaxActiveMorphTargets> active{};
                    const std::uint32_t n =
                        scene::activeMorphTargets(std::span<const float>(w.data() + run.x, run.y), active);
                    for (std::uint32_t k = 0; k < n; ++k) {
                        record[k * 2] = static_cast<float>(active[k].target);
                        record[k * 2 + 1] = active[k].weight;
                    }
                }
                std::memcpy(records, record.data(), sizeof(record));
                records += kMatrixBytes;
            }
        }
        uploadedVersions_[i] = rig.paletteVersion;
        stats_.joints += joints * 2;
        lo = std::min(lo, sliceBytes * i);
        hi = std::max(hi, sliceBytes * (i + 1));
    }
    if (hi > lo) {
        // One write covering the rigs that changed. Contiguous rather than per rig because a scene
        // whose characters all move writes once, and one that has a single mover writes one slice.
        gpu::writeBuffer(context_.queue(), jointBuffer_, lo, staging_.data() + lo, hi - lo);
        stats_.uploadBytes = hi - lo;
    }
}

void SkinningRenderer::uploadMorphTargets(const scene::Scene& scene) {
    if (morphMeshVersion_ == scene.meshVersion && morphSceneIdentity_ == scene.identity &&
        morphBase_.size() == scene.meshes.size()) {
        return;
    }
    morphMeshVersion_ = scene.meshVersion;
    morphSceneIdentity_ = scene.identity;
    morphBase_.assign(scene.meshes.size(), kNoMorphBase);
    // The default storage binding limit, and what an object record's float lane holds exactly (2^24 vec4s).
    wgpu::Limits limits{};
    context_.device().GetLimits(&limits);
    const std::uint64_t budget = std::min<std::uint64_t>(limits.maxStorageBufferBindingSize, 1ULL << 28);
    std::uint64_t vec4s = 0;
    std::uint32_t meshes = 0;
    for (std::size_t m = 0; m < scene.meshes.size(); ++m) {
        const scene::MeshData& mesh = scene.meshes[m];
        if (!mesh.morphed() || !mesh.skinned() || !mesh.morph.valid(mesh.vertices.size())) {
            continue;
        }
        const std::uint64_t need = 2ULL * mesh.morph.count * mesh.vertices.size();
        if ((vec4s + need) * 16 > budget) {
            log::warn("mesh '{}': its morph targets do not fit the {} MiB morph buffer; drawn without them",
                      mesh.name, budget >> 20);
            continue;
        }
        morphBase_[m] = static_cast<std::uint32_t>(vec4s);
        vec4s += need;
        ++meshes;
    }
    std::vector<glm::vec4> packed(std::max<std::uint64_t>(vec4s, 2), glm::vec4(0.0f));
    for (std::size_t m = 0; m < scene.meshes.size(); ++m) {
        if (morphBase_[m] == kNoMorphBase) {
            continue;
        }
        const scene::MeshData& mesh = scene.meshes[m];
        const std::size_t count = std::size_t{mesh.morph.count} * mesh.vertices.size();
        glm::vec4* dst = packed.data() + morphBase_[m];
        for (std::size_t i = 0; i < count; ++i) {
            dst[2 * i] = glm::vec4(mesh.morph.positions[i], 0.0f);
            dst[2 * i + 1] = glm::vec4(mesh.morph.normals[i], 0.0f);
        }
    }
    const std::uint64_t bytes = packed.size() * sizeof(glm::vec4);
    if (bytes != morphBufferBytes_ || !morphBuffer_) {
        wgpu::BufferDescriptor desc{};
        desc.label = "morph-offsets";
        desc.size = bytes;
        desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        morphBuffer_ = context_.device().CreateBuffer(&desc);
        morphBufferBytes_ = bytes;
        rebuildObjectGroup();
    }
    gpu::writeBuffer(context_.queue(), morphBuffer_, 0, packed.data(), bytes);
    stats_.morphMeshes = meshes;
    stats_.morphBytes = static_cast<std::uint32_t>(std::min<std::uint64_t>(bytes, 0xFFFFFFFFu));
}

glm::vec4 SkinningRenderer::morphLane(const scene::Scene& scene, const scene::Entity& entity,
                                      const Slice& slice) const {
    if (!slice.valid() || entity.morphFirst == scene::Entity::kNoMorph || entity.mesh >= morphBase_.size() ||
        morphBase_[entity.mesh] == kNoMorphBase || entity.rig >= scene.rigs.size()) {
        return glm::vec4(0.0f);
    }
    const scene::MeshData& mesh = scene.meshes[entity.mesh];
    const std::vector<glm::uvec2>& runs = scene.rigs[entity.rig].skeleton.morphRuns;
    for (std::size_t r = 0; r < runs.size(); ++r) {
        if (runs[r].x == entity.morphFirst && runs[r].y == mesh.morph.count) {
            const auto record = slice.jointCount * 2 + static_cast<std::uint32_t>(r) * kMorphRecordMatrices;
            return glm::vec4(static_cast<float>(morphBase_[entity.mesh]), static_cast<float>(mesh.vertices.size()),
                             static_cast<float>(record), 1.0f);
        }
    }
    return glm::vec4(0.0f);
}

SkinningRenderer::Slice SkinningRenderer::slice(scene::RigId rig) const {
    if (rig >= slices_.size()) {
        return {};
    }
    return slices_[rig];
}

} // namespace avgen::rendering
