#pragma once

// GPU skinning (ADR-086). Owns everything the skinned draw path needs that the static one does
// not: the joint-matrix buffer, its bind group, and the four pipeline variants built from
// shaders/pbr_skinned.wgsl. It lives in its own file so the scene renderer gains a pipeline choice
// and one extra dynamic offset at three draw sites rather than a subsystem.
//
// Bind groups. A skinned pipeline uses the scene's frame (0), material (2) and IBL (3) groups
// unchanged; only group 1 differs, adding the palette at binding 1 beside the ObjectUniforms that
// were always at binding 0. Both are bound with dynamic offsets, so one bind group serves every
// skinned draw in the frame.
//
// Buffer layout. One 256-byte-aligned slice per rig, holding the current palette followed by the
// palette the rig was drawn with last frame; the shader reads the joint count from
// ObjectUniforms::ids.w. The slice size is the largest rig in the scene, not kMaxPaletteJoints, so
// a 49-joint character costs 6 KB and not 32.

#include "rendering/draft.hpp"
#include "rendering/compiled_materials.hpp"

#include <functional>
#include <memory>
#include <span>
#include "core/error.hpp"
#include "scene/scene.hpp"

#include <webgpu/webgpu_cpp.h>

#include <cstdint>
#include <vector>

namespace avgen::gpu {
class Context;
class ShaderLibrary;
} // namespace avgen::gpu

namespace avgen::rendering {

struct SkinningStats {
    std::uint32_t morphMeshes = 0; // meshes whose morph targets are on the GPU
    std::uint32_t morphBytes = 0;  // the size of the morph offset buffer
    std::uint32_t rigs = 0;        // rigs with a palette on the GPU this frame
    std::uint32_t joints = 0;      // joint matrices uploaded this frame (0 when nothing moved)
    std::uint32_t uploadBytes = 0; // bytes written to the joint buffer this frame
    std::uint32_t draws = 0;       // skinned draws recorded this frame, across every pass
    std::uint32_t sharedSlices = 0; // ADR-2116: rigs drawn from another rig's slice (same palettes)
};

class SkinningRenderer {
public:
    // ADR-2200/2201: the skinned crowd in Draft. Reduced = non-hero skinned entities cast no shadow (the renderer half;
    // posing rate, LOD and proxies are the crowd system's). Never a change to what is simulated or posed.
    [[nodiscard]] static constexpr DraftDeclaration draftDeclaration() {
        return {"crowd", "Crowd", DraftTreatment::Reduced, "",
                static_cast<std::uint8_t>(draftBit(DraftTreatment::Full) | draftBit(DraftTreatment::Reduced))};
    }
    // Where one rig's matrices live. `offset` is the dynamic offset for group 1 binding 1.
    struct Slice {
        std::uint32_t offset = 0;
        std::uint32_t jointCount = 0;
        [[nodiscard]] bool valid() const { return jointCount > 0; }
    };

    SkinningRenderer(gpu::Context& context, gpu::ShaderLibrary& shaders);

    // `objectUniforms` is the scene renderer's own object buffer: the skinned path binds exactly
    // the same ObjectUniforms, from the same slots, so a skinned entity and a static one describe
    // themselves identically.
    // ADR-703: `entityFx` is the scene renderer's per-entity effect records (FXL), bound at binding
    // 2 exactly as the static entity layout binds them, because the skinned pipeline runs the same
    // `fs_main` and that fragment stage reads them.
    [[nodiscard]] Result<void> init(const wgpu::BindGroupLayout& frameLayout,
                                    const wgpu::BindGroupLayout& materialLayout,
                                    const wgpu::BindGroupLayout& iblLayout, const wgpu::Buffer& objectUniforms,
                                    std::uint64_t objectSize, const wgpu::Buffer& entityFx,
                                    std::uint64_t entityFxSize, wgpu::TextureFormat colorFormat,
                                    wgpu::TextureFormat depthFormat);
    // ADR-128: the scene renderer's object buffer grows with the frame, and when it is replaced
    // this group's binding 0 still names the old one. Called by whoever replaced it, so the skinned
    // path cannot be left reading a buffer nobody is writing any more. ADR-703: the same for the
    // effect-record buffer at binding 2.
    void setObjectBuffer(const wgpu::Buffer& objectUniforms, std::uint64_t objectSize, const wgpu::Buffer& entityFx,
                         std::uint64_t entityFxSize);

    // Recompiles pbr_skinned.wgsl and rebuilds the pipelines; the previous ones are kept on failure.
    [[nodiscard]] Result<void> reload();

    // Sizes the joint buffer for this scene's rigs and uploads the palettes that changed. Cheap and
    // idempotent: a frame in which no rig re-posed writes nothing.
    void update(const scene::Scene& scene);
    // Holds the palettes the GPU already has (renderer forensics 4.5, "freeze animation"). Distinct
    // from disabling animation, which draws the *bind* pose: this holds whatever pose was current
    // when the arm was set, so a character stops moving in place rather than snapping to a T-pose.
    // Implemented as "do not upload" rather than as a copy of the scene's state, because the palette
    // on the GPU is already the thing being frozen and a second copy is a second thing to keep true.
    void setFrozen(bool frozen) { frozen_ = frozen; }
    [[nodiscard]] bool frozen() const { return frozen_; }

    // The slice for `rig`, or a zero slice when the rig has no palette on the GPU.
    [[nodiscard]] Slice slice(scene::RigId rig) const;
    // Morph targets. The object record's `morph` lane for an entity drawn from `slice`: (first offset of the mesh in
    // the morph buffer, its vertex count, the run's active-target record in the slice, 1), or all zero when it does
    // not morph (no targets, no run, or the mesh did not fit the buffer).
    [[nodiscard]] glm::vec4 morphLane(const scene::Scene& scene, const scene::Entity& entity, const Slice& slice) const;
    // The record of a rig's morph run: this frame's active targets, then last frame's, two mat4s from the slice's
    // start. The palettes come first (2 x joints), then two per run in Skeleton::morphRuns order.
    static constexpr std::uint32_t kMorphRecordMatrices = 2;
    [[nodiscard]] bool ready() const { return ready_; }

    // ADR-1812: the compiled-materials variant's pipeline when one is ready for this frame's programs.
    [[nodiscard]] wgpu::RenderPipeline litPipeline(bool blend, bool doubleSided) const;
    // ADR-1812: material programs compiled into the skinned lit pipelines (see SceneRenderer::setCompiledMaterials).
    void setCompiledMaterials(CompiledMaterialsMode mode);
    void noteMaterialPrograms(std::span<const scene::MaterialProgramGpu> programs, std::uint32_t litFeatures = 0x3FFu);
    [[nodiscard]] std::size_t compiledMaterialsPending() const;
    void waitForCompiledMaterials();
    void setCompiledMaterialsSuppressed(bool suppressed); // the `interpreted` arm
    // `cullBack` (ADR-3365): without the back faces, for the prepass of a rig whose colour leaves them out.
    [[nodiscard]] const wgpu::RenderPipeline& depthPipeline(bool cullBack) const { return cullBack ? depthCull_ : depthOnly_; }
    // ADR-3446: the depth of every covering fragment of a blended mesh (no coverage dither)
    [[nodiscard]] const wgpu::RenderPipeline& seeDepthPipeline() const { return depthSee_; }
    // ADR-1813: the prepass variant that also writes the surface normal for GTAO (RGBA16Float, fs_depth_normal).
    [[nodiscard]] const wgpu::RenderPipeline& depthNormalPipeline(bool cullBack) const {
        return cullBack ? depthNormalCull_ : depthNormal_;
    }
    [[nodiscard]] const wgpu::BindGroup& objectBindGroup() const { return objectGroup_; }

    [[nodiscard]] const SkinningStats& stats() const { return stats_; }
    void resetFrameStats() { stats_.draws = 0; }
    void countDraw() { ++stats_.draws; }
    void restoreDraws(decltype(SkinningStats::draws) draws) { stats_.draws = draws; } // ADR-3274: another band of a pass

    // The vertex buffer layout of a skinned mesh's influence stream (slot 1), exposed so the mesh
    // upload and the pipelines cannot disagree about it.
    static constexpr std::uint32_t kInfluenceSlot = 1;

private:
    Result<void> createPipelines(const wgpu::ShaderModule& module);
    // The descriptor of one skinned pipeline, handed to `use` (which creates or starts it).
    void describePipeline(const wgpu::ShaderModule& module, const char* label, bool isBlend, bool doubleSided,
                          bool depthOnly, const std::function<void(const wgpu::RenderPipelineDescriptor&)>& use,
                          bool writeNormal = false, std::uint32_t litFeatures = 0x3FFu, bool everyFragment = false);
    std::unique_ptr<CompiledMaterialVariants> compiled_; // ADR-1812: opaque cull, opaque two-sided, blend
    void ensureBuffer(std::uint32_t sliceBytes, std::uint32_t rigCount);
    void rebuildObjectGroup();
    void uploadMorphTargets(const scene::Scene& scene);

    gpu::Context& context_;
    gpu::ShaderLibrary& shaders_;
    wgpu::BindGroupLayout objectLayout_;
    wgpu::PipelineLayout pipelineLayout_;
    wgpu::ShaderModule module_;
    wgpu::RenderPipeline depthNormal_; // ADR-1813
    wgpu::RenderPipeline depthNormalCull_; // ADR-3365
    wgpu::RenderPipeline depthCull_;
    wgpu::RenderPipeline opaqueCull_;
    wgpu::RenderPipeline opaqueNoCull_;
    wgpu::RenderPipeline blend_;
    wgpu::RenderPipeline depthOnly_;
    wgpu::RenderPipeline depthSee_;
    wgpu::Buffer objectUniforms_;
    std::uint64_t objectSize_ = 0;
    wgpu::Buffer entityFx_;
    std::uint64_t entityFxSize_ = 0;
    wgpu::Buffer jointBuffer_;
    // Every morphing mesh's offsets, end to end (vec4 pairs: position, normal), and where each mesh starts (in vec4s;
    // kNoMorphBase for a mesh with none). Rebuilt when the scene's meshes change.
    static constexpr std::uint32_t kNoMorphBase = 0xFFFFFFFFu;
    wgpu::Buffer morphBuffer_;
    std::uint64_t morphBufferBytes_ = 0;
    std::vector<std::uint32_t> morphBase_;
    std::uint64_t morphMeshVersion_ = ~0ULL;
    std::uint64_t morphSceneIdentity_ = 0;
    wgpu::BindGroup objectGroup_;
    std::uint32_t sliceBytes_ = 0;
    std::uint32_t sliceCount_ = 0;
    bool frozen_ = false;
    wgpu::TextureFormat colorFormat_ = wgpu::TextureFormat::RGBA16Float;
    wgpu::TextureFormat depthFormat_ = wgpu::TextureFormat::Depth24Plus;
    std::vector<Slice> slices_;
    std::vector<std::uint64_t> uploadedVersions_;
    std::vector<std::uint8_t> staging_;
    const scene::Scene* scene_ = nullptr;
    std::uint64_t sceneIdentity_ = 0; // ADR-1394: the address is not an identity (a new project's scene can reuse it)
    SkinningStats stats_;
    bool ready_ = false;
};

} // namespace avgen::rendering
