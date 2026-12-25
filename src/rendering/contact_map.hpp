#pragma once
// ADR-3235: the contact map's GPU half: scene::Scene::presses drawn from above into a texture around the camera, which
// the plants' vertex stages read (shaders/common.wgsl `contactPush`). Drawn whole every frame from this frame's presses,
// so it holds nothing from the frame before.
//
// Gate: with no press near the camera nothing is drawn, uploaded or allocated, `lane().w` is 0 and no vertex reads it.

#include "contact/press.hpp"
#include "core/error.hpp"
#include "rendering/contact_map_view.hpp"
#include "scene/scene.hpp"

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

struct ContactMapStats {
    std::uint32_t presses = 0; // drawn this frame, both layers
    std::uint64_t bytes = 0;   // what the map holds, once anything has needed it
};

class ContactMap {
public:
    [[nodiscard]] Result<void> init(gpu::Context& context, gpu::ShaderLibrary& shaders);
    [[nodiscard]] Result<void> reload(gpu::ShaderLibrary& shaders);

    // Before the frame's uniforms and bind groups are written.
    void update(const scene::Scene::Presses& presses, const glm::vec3& camera);
    // Before anything that draws a plant.
    void encode(wgpu::CommandEncoder& encoder, gpu::FrameTimeline& timeline);

    [[nodiscard]] glm::vec4 lane() const { return lane_; } // FrameUniforms::contactMap
    [[nodiscard]] glm::vec4 bounds() const { return bounds_; } // FrameUniforms::contactBounds
    [[nodiscard]] const wgpu::TextureView& view() const { return texture_ ? view_ : placeholder_; }
    [[nodiscard]] const wgpu::Texture& texture() const { return texture_; } // null until something was pressed
    [[nodiscard]] const wgpu::Sampler& sampler() const { return sampler_; }
    [[nodiscard]] const ContactMapStats& stats() const { return stats_; }

private:
    struct Gpu { // shaders/contact_map.wgsl Press
        glm::vec2 at, along;
        float radius, amount;
        glm::vec2 unused;
    };
    static_assert(sizeof(Gpu) == 32);

    gpu::Context* context_ = nullptr;
    wgpu::BindGroupLayout groupLayout_;
    wgpu::PipelineLayout layout_;
    wgpu::RenderPipeline pipeline_;
    wgpu::Buffer uniform_, buffer_;
    std::uint64_t capacity_ = 0;
    wgpu::BindGroup group_;
    wgpu::Texture texture_, placeholderTexture_;
    wgpu::TextureView view_, placeholder_, layers_[2];
    wgpu::Sampler sampler_;
    std::vector<contact::Press> near_;
    std::vector<Gpu> staging_;
    std::uint32_t counts_[2] = {0, 0}; // now, a frame ago
    glm::vec4 lane_{0.0f};
    glm::vec4 bounds_{0.0f};
    ContactMapStats stats_;
};

} // namespace avgen::rendering
