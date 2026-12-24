#pragma once

// Built-in image formation chain (ADR-016, ADR-039) over the transient pool. The order is fixed
// and documented in docs/image-formation.md:
//
//   scene HDR -> [metering of the pre-exposure image] -> [exposure] -> [defocus] -> [motion blur]
//             -> [lens distortion + chromatic aberration]
//             -> [bloom: prefilter, downsample chain, energy-conserving upsample chain]
//             -> [halation pyramid + anamorphic streaks: the "wide" tier]
//             -> composite (bloom + wide tier + colour grade) -> [fxaa] -> [sharpen]
//             -> HDR result for tone mapping.
//
// The defocus pass is one circle-of-confusion gather driven either by distance from the focus
// plane (depth of field, ADR-037) or by distance from a band across the frame (the tilt-shift,
// ADR-079), or by both at once, whichever circle is larger.
//
// Passes run only when their settings are active. With everything off and a unit exposure the
// chain is a SINGLE COMPOSITE PASS carrying the grade -- not a pass-through: `run()` always encodes
// the composite and always returns a pool texture, never `in.sceneHdr`, and at default grade
// settings `fs_composite` is the identity only to within a float ulp (`pow(x, 1.0)` lowers to
// `exp2(log2(x))` and runs twice, `max(colour, 1e-5)` lifts true black, and the 0.18 divide and
// multiply do not cancel in binary floating point).
//
// This sentence used to say "the input is returned unchanged", and docs/image-look-spec.md quoted
// it as proof that the spec's own no-change guarantee already existed. It did not. A feature that
// must not change the image therefore proves it DIFFERENTIALLY -- against the same build without
// the feature -- rather than against the scene HDR, which is a comparison that could never pass
// (ADR-368, ADR-182). docs/image-formation.md has the long version.
//
// Selective post (bloom weighted by emission, sharpening masked by
// object identifier) uses the ADR-035 auxiliary targets when the caller supplies them in
// PostFrameInputs, and silently falls back to the luminance-only behaviour when it does not.

#include "rendering/draft.hpp"
#include "core/error.hpp"
#include "gpu/transient_pool.hpp"
#include "scene/camera.hpp"
#include "scene/composition_data.hpp"
#include "scene/post_settings.hpp"

#include <glm/glm.hpp>
#include <webgpu/webgpu_cpp.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::gpu {
class Context;
class FrameTimeline;
class ShaderLibrary;
} // namespace avgen::gpu

namespace avgen::rendering {

struct PostFrameInputs {
    // ADR-1094: QualitySettings::postEffectQuality (1 = as authored): the depth of field's tap cap scales with it.
    float effectQuality = 1.0f;
    wgpu::TextureView sceneHdr;
    wgpu::TextureView depth;
    // ADR-035 auxiliary targets, optional. Null (the normal case today) disables the selective
    // paths without changing the image: `emission` weights bloom, `identifier` masks sharpening.
    wgpu::TextureView emission;
    wgpu::TextureView identifier;
    // ADR-1072: the normal + roughness target (rg = octahedral normal), for the outline's crease
    // test. Null drops that test; the depth and object edges still draw.
    wgpu::TextureView normal;
    // ADR-040: the RG16F per-pixel screen motion. Null skips motion blur entirely - there is no
    // longer a camera-only fallback, because it disagreed with everything that moves on its own.
    wgpu::TextureView velocity;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    glm::mat4 prevViewProj{1.0f};
    glm::mat4 invViewProj{1.0f};
    glm::vec3 cameraPos{0.0f};
    std::uint64_t frameIndex = 0;
    double renderTime = 0.0;    // ADR-1065: timeline seconds, what the glitch's hashed epochs are a function of
    float tapScale = 1.0f;      // ADR-1065: QualitySettings::postEffectTapScale
    const scene::PostSettings* settings = nullptr;
    // ADR-038: the scene's depth layers grade contrast and saturation by distance (atmospheric
    // perspective). Null, or a scene with no layers, leaves the grade uniform across the frame.
    const scene::CompositionData* composition = nullptr;
    // Forensic isolation (ADR-187): false skips the FXAA output stage whatever the scene authored.
    // An arm rather than a quality setting -- the scene's `post/output/antialias` is where the
    // amount is chosen, and this is how a person asks "is the crawl I am looking at this stage?"
    // without editing the scene and having to put it back.
    bool antialias = true;
};

struct PostStats {
    std::uint32_t passes = 0;
    std::uint32_t width = 0, height = 0;          // ADR-1091: the size the chain ran at (the internal size)
    double postMs = -1.0;            // GPU time of the whole chain (the "post/" prefix on the timeline)
    std::uint32_t bloomLevels = 0;
    std::uint32_t halationLevels = 0;
    std::uint32_t anamorphicTaps = 0; // taps a side the streak spent; 0 when it did not run
    // ADR-917: what the chain did with the frame's size. `pixelScale` is height / referenceHeight;
    // the rest are the numbers it produced, in this frame's pixels, so a test can read that a
    // setting reached the pass rather than infer it from the picture alone.
    float pixelScale = 1.0f;
    float anamorphicReach = 0.0f;       // the streak's reach in quarter-resolution texels (0 = off)
    std::uint32_t motionBlurTile = 0;   // velocity tile edge in pixels (0 = motion blur did not run)
    float motionBlurRadius = 0.0f;      // the smear's clamp in pixels
    std::uint32_t lookOctaves = 0;      // extra octaves the look stage's low-pass was taken down
    std::uint32_t pyramidBoxOctaves = 0; // whole octaves the frame was box-filtered by before the
                                         // bloom and halation pyramids read it (the reference's size)
    float exposureScale = 1.0f;      // the linear scale applied before bloom
    float exposureEv100 = 0.0f;      // the EV in force (scene-referred; see scene/camera.hpp)
    float meteredLuminance = -1.0f;  // the previous frame's centre-weighted luminance (-1 = none)
};

// ---- diagnostic capture (docs/post-artifact-forensics.md) --------------------------------------
//
// A post chain can only be judged on its final frame, which is how three plausible fixes for the
// water artifact were shipped without anyone knowing which stage produced it. Arming a capture
// makes run() keep a handle on every intermediate it renders, so the question "which target does
// the pattern first exist in" is a readback rather than an opinion.
//
// Arming changes exactly one thing about what the chain does: the pyramid and wide textures are
// allocated with CopySrc, which they otherwise lack and which nothing samples. Every pass, every
// uniform and every resolution is the production one.
//
// The handles alias transient-pool entries, which the pool reclaims at the end of the frame. Read
// them back before rendering anything else.
struct PostCaptureStage {
    std::string name;
    gpu::TransientTexture texture;
};

struct PostCapture {
    std::vector<PostCaptureStage> stages;
    [[nodiscard]] const gpu::TransientTexture* find(std::string_view name) const;
};

class PostProcessor {
public:
    // ADR-2200: motion blur and depth of field in Draft: Hidden (the live gates closed). Bloom, grade and FXAA stay
    // Full -- they are cheap and they carry the look.
    [[nodiscard]] static constexpr DraftDeclaration motionBlurDofDraftDeclaration() {
        return {"motionBlurDof", "Motion blur and DoF", DraftTreatment::Hidden, "",
                static_cast<std::uint8_t>(draftBit(DraftTreatment::Full) | draftBit(DraftTreatment::Hidden))};
    }
    PostProcessor(gpu::Context& context, gpu::ShaderLibrary& shaders);
    [[nodiscard]] Result<void> init();
    [[nodiscard]] Result<void> reload();

    // Encodes the chain and returns the view to tone-map (a pool texture, or the input itself).
    wgpu::TextureView run(wgpu::CommandEncoder& encoder, const PostFrameInputs& inputs, gpu::TransientPool& pool);
    // The texture behind the view run() returned this frame; null when the input passed through.
    [[nodiscard]] const wgpu::Texture& outputTexture() const { return output_; }
    [[nodiscard]] const PostStats& stats() const { return stats_; }

    // Diagnostic capture, off unless a caller arms it (see PostCapture above). `armCapture` clears
    // anything held from a previous frame; `takeCapture` hands over what the last run() recorded
    // and disarms, so a capture is never silently left running.
    void armCapture();
    [[nodiscard]] PostCapture takeCapture();
    [[nodiscard]] bool capturing() const { return capturing_; }

    // Auto-exposure state (ADR-037). It is part of render state: reset it when a render job seeks
    // or a scene is swapped so an offline render reproduces a live one exactly.
    [[nodiscard]] const scene::ExposureState& exposureState() const { return exposureState_; }
    void resetExposure();

    static constexpr wgpu::TextureFormat kHdrFormat = wgpu::TextureFormat::RGBA16Float;
    // Matches SceneRenderer's velocity target (ADR-035); the motion-blur tiles use it too.
    static constexpr wgpu::TextureFormat kVelocityFormat = wgpu::TextureFormat::RG16Float;

    // The shared frame timeline every post pass marks itself on (gpu/frame_timeline.hpp).
    void setTimeline(gpu::FrameTimeline* timeline) { timeline_ = timeline; }

private:
    static constexpr std::uint32_t kMaxDepthLayers = 6; // shaders/post.wgsl PostUniforms

    struct Uniforms {
        glm::vec2 texelSize;
        glm::vec2 outputSize;
        glm::vec4 params0;
        glm::vec4 params1;
        glm::vec4 params2;
        glm::vec4 params3;
        glm::vec4 params4;
        glm::vec4 lift;
        glm::vec4 gamma;
        glm::vec4 gain;
        glm::vec4 tintA;
        glm::vec4 tintB;
        glm::vec4 cameraPos;
        glm::mat4 prevViewProj;
        glm::mat4 invViewProj;
        // ADR-038 depth layers, as (start, end, contrast, saturation). Unused slots are zero and
        // the count rides in params2.y, so a scene with no layers writes an identity grade.
        glm::vec4 depthLayers[kMaxDepthLayers];
    };
    static_assert(sizeof(Uniforms) == 16 + 16 * 11 + 128 + 16 * kMaxDepthLayers);
    static constexpr std::uint32_t kSlotStride = 512; // dynamic-offset alignment safe
    static constexpr std::uint32_t kMaxSlots = 96;
    static constexpr std::uint64_t kMeterReadbackBytes = 256; // one row, alignment-safe

    struct PassTextures {
        wgpu::TextureView source;
        wgpu::TextureView second;
        wgpu::TextureView third;
        wgpu::TextureView depth;
        wgpu::TextureView emission;
        wgpu::TextureView identifier;
    };

    Result<void> createPipelines(const wgpu::ShaderModule& module);
    Result<wgpu::RenderPipeline> makePipeline(const wgpu::ShaderModule& module, const char* entry,
                                             wgpu::TextureFormat format = kHdrFormat);
    void runPass(wgpu::CommandEncoder& encoder, const wgpu::RenderPipeline& pipeline, const gpu::TransientTexture& target,
                 const PassTextures& textures, const Uniforms& uniforms);
    // Convenience for the many passes that only bind `source` (and optionally `second`/`depth`).
    void runPass(wgpu::CommandEncoder& encoder, const wgpu::RenderPipeline& pipeline, const gpu::TransientTexture& target,
                 const wgpu::TextureView& source, const wgpu::TextureView& second, const wgpu::TextureView& depth,
                 const Uniforms& uniforms);
    // Reads back the 1x1 metering result the previous frame produced (blocking, deterministic).
    // Returns false when nothing has been metered yet.
    bool takeMeasurement(float& luminance);
    // Encodes the metering reduction of the pre-exposure image and the readback copy.
    void encodeMetering(wgpu::CommandEncoder& encoder, const PostFrameInputs& in, gpu::TransientPool& pool,
                        const Uniforms& base);
    // The assembled pyramid: the finest level that carries weight, and its size. Its consumers
    // sample it by UV through a linear sampler, so it may be coarser than the pyramid's first level.
    struct PyramidResult {
        wgpu::TextureView view;
        std::uint32_t width = 0;
    };
    // Downsample/upsample pyramid over an already-prefiltered base (`scene::planPyramid`, ADR-917,
    // gives each step its blend). The upsample stops at the finest level with any weight: a frame
    // finer than the reference builds levels below that which exist only as downsample steps, and
    // upsampling through them would add nothing but blur -- a tent each, at the texel of the level
    // below, which is exactly what made the glow at 4x the reference softer than its preview's.
    // At or below the reference level 0 always carries weight (1 - blend >= 0.05), so the chain
    // there is the pre-ADR-917 chain. `tier` names the pyramid for a diagnostic capture ("bloom" /
    // "halation") and is unused otherwise.
    PyramidResult buildPyramid(wgpu::CommandEncoder& encoder, gpu::TransientPool& pool, const Uniforms& base,
                               std::vector<gpu::TransientTexture>& down, float spread, const scene::PyramidPlan& plan,
                               const char* tier);
    // Records one intermediate when a capture is armed; a no-op otherwise.
    void captureStage(std::string name, const gpu::TransientTexture& texture);
    // The usage the pyramid and wide textures are allocated with: CopySrc only while capturing.
    [[nodiscard]] wgpu::TextureUsage pyramidUsage() const;

    gpu::Context& context_;
    gpu::ShaderLibrary& shaders_;
    gpu::FrameTimeline* timeline_ = nullptr;
    const char* stage_ = "post"; // which stage the pass being encoded belongs to
    bool initialised_ = false;
    wgpu::BindGroupLayout layout_;
    wgpu::PipelineLayout pipelineLayout_;
    wgpu::RenderPipeline exposure_;
    wgpu::RenderPipeline meterPrefilter_;
    wgpu::RenderPipeline meterReduce_;
    wgpu::RenderPipeline prefilter_;
    wgpu::RenderPipeline halationPrefilter_;
    wgpu::RenderPipeline downsample_;
    wgpu::RenderPipeline upsample_;
    wgpu::RenderPipeline wide_;
    wgpu::RenderPipeline lens_;
    wgpu::RenderPipeline glitch_;  // ADR-1065
    wgpu::RenderPipeline display_; // ADR-1065
    wgpu::RenderPipeline outline_; // ADR-1072
    wgpu::RenderPipeline composite_;
    wgpu::RenderPipeline fxaa_;
    wgpu::RenderPipeline sharpen_;
    wgpu::RenderPipeline dof_;
    wgpu::RenderPipeline motionBlur_;
    wgpu::RenderPipeline velocityTileMax_;
    wgpu::RenderPipeline velocityNeighbourMax_;
    // Cinematic integration (Image/Look §68); appended, never inserted.
    wgpu::RenderPipeline lookAtmos_;
    wgpu::RenderPipeline lookBlur_;
    wgpu::RenderPipeline look_;
    // ADR-917; appended, never inserted. A 2x2 box for the pyramid levels finer than the
    // reference's first, and the tile maximum in two passes for tiles past the single pass's 40 px.
    wgpu::RenderPipeline boxDown_;
    wgpu::RenderPipeline velocityTileMaxRows_;
    wgpu::RenderPipeline velocityTileMaxColumns_;
    wgpu::Sampler sampler_;
    wgpu::Buffer uniforms_;
    std::uint32_t slot_ = 0;
    wgpu::Texture black_;
    wgpu::TextureView blackView_;
    wgpu::Texture depthPlaceholder_;
    wgpu::TextureView depthPlaceholderView_;
    wgpu::Texture idPlaceholder_;
    wgpu::TextureView idPlaceholderView_;
    // ADR-385: a RING, not one buffer. With a single buffer `takeMeasurement` mapped the copy
    // issued by the PREVIOUS frame, which on a pipelined renderer has often not executed yet, so
    // the blocking map drained the pipeline -- measured at +1.577 ms of CPU per frame. Reading the
    // slot written two frames ago instead means the copy has long landed and the map returns
    // without a stall. Two slots is exactly enough: `takeMeasurement` reads the slot
    // `encodeMetering` is about to overwrite, which with two slots is the one written two frames
    // back.
    static constexpr std::uint32_t kMeterSlots = 2;
    std::array<wgpu::Buffer, kMeterSlots> meterReadback_;
    std::array<bool, kMeterSlots> meterPending_{}; // a copy into that slot is in flight
    std::uint32_t meterSlot_ = 0;                  // the slot to read now and write next
    bool haveMeasurement_ = false;
    float measuredLuminance_ = 0.0f;
    scene::ExposureState exposureState_;
    PostStats stats_;
    // ADR-917: the chain height and reference the scale was last reported for, so a resize is said
    // once rather than every frame.
    std::uint32_t loggedScaleHeight_ = 0;
    float loggedScaleReference_ = 0.0f;
    wgpu::Texture output_;
    bool capturing_ = false;
    PostCapture capture_;
};

} // namespace avgen::rendering
