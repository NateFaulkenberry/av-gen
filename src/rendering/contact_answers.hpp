#pragma once
// ADR-3238: the scene's answers to its contacts, drawn: glows into a map from above that every lit surface reads
// (common.wgsl `contactGlow`), rings for the water, and bursts as specks in the scene pass. Both whole every frame from this frame's
// `scene::ContactAnswers`; nothing is held from the frame before.
//
// Gate: with no glow near the camera nothing is drawn, uploaded or allocated and `lane().w` is 0, which no surface reads
// past; with no burst the pass is not touched. Ripples are read by the water's own shading (water.wgsl), which has none to go
// through.

#include "core/error.hpp"
#include "scene/contact_answers.hpp"

#include <webgpu/webgpu_cpp.h>

#include <cstdint>
#include <span>
#include <vector>

namespace avgen::gpu {
class Context;
class ShaderLibrary;
class FrameTimeline;
} // namespace avgen::gpu

namespace avgen::rendering {

struct ContactAnswersStats {
    std::uint32_t glows = 0;  // drawn this frame
    std::uint32_t bursts = 0;
    std::uint32_t specks = 0;
    std::uint32_t ripples = 0;
    std::uint64_t bytes = 0; // what the glow map holds, once anything has needed it
};

class ContactAnswersRenderer {
public:
    // The map, whose view the frame's bind groups name.
    [[nodiscard]] Result<void> initMap(gpu::Context& context, gpu::ShaderLibrary& shaders);
    [[nodiscard]] Result<void> initBursts(gpu::ShaderLibrary& shaders, wgpu::TextureFormat hdrFormat, wgpu::TextureFormat depthFormat,
                                          const wgpu::BindGroupLayout& frameLayout);
    [[nodiscard]] Result<void> reload(gpu::ShaderLibrary& shaders);

    // Before the frame's uniforms and bind groups are written.
    void update(const scene::ContactAnswers& answers, const glm::vec3& camera);
    // Before anything that shades a surface.
    void encode(wgpu::CommandEncoder& encoder, gpu::FrameTimeline& timeline);
    // Into the open scene pass, among what is blended over it. True when it bound anything.
    bool draw(wgpu::RenderPassEncoder& pass, const wgpu::BindGroup& frameGroup, const std::vector<scene::ContactBurst>& bursts,
              const glm::vec3& camera, float step);

    [[nodiscard]] glm::vec4 lane() const { return lane_; } // FrameUniforms::contactGlow
    [[nodiscard]] glm::vec4 bounds() const { return bounds_; } // FrameUniforms::contactGlowBounds
    [[nodiscard]] const wgpu::TextureView& view() const { return texture_ ? view_ : placeholder_; }
    [[nodiscard]] const wgpu::Buffer& ripples() const { return ripples_; }
    static constexpr std::uint32_t kMostRipples = 64; // shaders/water.wgsl ContactRipples
    static constexpr std::uint64_t kRipplesBytes = 16 + kMostRipples * 32;
    [[nodiscard]] const ContactAnswersStats& stats() const { return stats_; }

private:
    struct GpuGlow { // shaders/contact_glow.wgsl Glow
        glm::vec3 at;
        float radius;
        glm::vec3 radiance;
        float toClip;
    };
    static_assert(sizeof(GpuGlow) == 32);
    struct GpuBurst { // shaders/contact_burst.wgsl Burst
        glm::vec3 at;
        float age;
        glm::vec3 normal;
        float ageBefore;
        glm::vec3 along;
        float life;
        glm::vec3 color;
        float glow;
        float size, speed, spread, fall;
        std::uint32_t seed;
        float wide;
        std::uint32_t lies;
        std::uint32_t unused;
    };
    static_assert(sizeof(GpuBurst) == 96);
    struct Array { // a storage buffer that grows, and its bind group
        wgpu::Buffer buffer;
        wgpu::BindGroup group;
        std::uint64_t capacity = 0;
    };
    void write(Array& array, const wgpu::BindGroupLayout& layout, const void* data, std::uint64_t bytes, const char* label);
    [[nodiscard]] Result<void> makeMapPipeline(gpu::ShaderLibrary& shaders);
    [[nodiscard]] Result<void> makeBurstPipeline(gpu::ShaderLibrary& shaders);

    gpu::Context* context_ = nullptr;
    wgpu::TextureFormat hdrFormat_ = wgpu::TextureFormat::RGBA16Float;
    wgpu::TextureFormat depthFormat_ = wgpu::TextureFormat::Depth24Plus;
    wgpu::BindGroupLayout glowLayout_, burstLayout_;
    wgpu::PipelineLayout glowPipelineLayout_, burstPipelineLayout_;
    wgpu::RenderPipeline glowPipeline_, burstPipeline_;
    Array glowArray_, burstArray_;
    wgpu::Buffer ripples_; // zero, and not written again, until something touches water
    wgpu::Texture texture_, placeholderTexture_;
    wgpu::TextureView view_, placeholder_, layers_[2];
    std::vector<GpuGlow> glows_;
    std::vector<GpuBurst> bursts_;
    std::vector<std::uint32_t> counts_;
    std::uint32_t layerCounts_[2] = {0, 0};
    glm::vec4 lane_{0.0f}, bounds_{0.0f};
    ContactAnswersStats stats_;
};

} // namespace avgen::rendering
