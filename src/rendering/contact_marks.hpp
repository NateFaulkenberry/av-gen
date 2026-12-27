#pragma once
// ADR-3247: the marks that contacts have left, drawn from above into maps every lit surface reads (common.wgsl
// `contactMark`). Whole every frame from this frame's `scene::ContactAnswers::marks`; nothing is held from the frame before.
//
// Gate: with no mark within the maps nothing is drawn, uploaded or allocated and `lane().w` is 0, which no surface reads past.

#include "core/error.hpp"
#include "rendering/contact_marks_view.hpp"

#include <webgpu/webgpu_cpp.h>

#include <array>
#include <cstdint>

namespace avgen::gpu {
class Context;
class ShaderLibrary;
class FrameTimeline;
} // namespace avgen::gpu

namespace avgen::rendering {

struct ContactMarksStats {
    std::uint32_t marks = 0; // drawn this frame
    std::uint64_t bytes = 0; // what the maps hold, once anything has needed them
};

class ContactMarksRenderer {
public:
    [[nodiscard]] Result<void> init(gpu::Context& context, gpu::ShaderLibrary& shaders);
    [[nodiscard]] Result<void> reload(gpu::ShaderLibrary& shaders);

    // Before the frame's uniforms and bind groups are written.
    void update(std::span<const scene::ContactMark> marks, const glm::vec3& camera, const glm::vec3& target, float fovDegrees);
    // Before anything that shades a surface.
    void encode(wgpu::CommandEncoder& encoder, gpu::FrameTimeline& timeline);

    [[nodiscard]] glm::vec4 lane() const { return lane_; }     // FrameUniforms::contactMarks
    [[nodiscard]] glm::vec4 bounds() const { return bounds_; } // FrameUniforms::contactMarkBounds
    [[nodiscard]] const wgpu::TextureView& ground() const { return maps_[0].view ? maps_[0].view : placeholders_[0]; }
    [[nodiscard]] const wgpu::TextureView& stain() const { return maps_[1].view ? maps_[1].view : placeholders_[1]; }
    [[nodiscard]] const wgpu::Texture& groundTexture() const { return maps_[0].texture; }
    [[nodiscard]] const ContactMarksStats& stats() const { return stats_; }

private:
    struct Map {
        wgpu::Texture texture;
        wgpu::TextureView view;
        std::array<wgpu::TextureView, 2 * kMarkLevels> layers; // the lower storey's levels, then the upper's
    };
    [[nodiscard]] Result<void> makePipeline(gpu::ShaderLibrary& shaders);
    void makeMaps(std::uint32_t storeys);

    gpu::Context* context_ = nullptr;
    wgpu::BindGroupLayout layout_;
    wgpu::PipelineLayout pipelineLayout_;
    wgpu::RenderPipeline pipeline_;
    wgpu::Buffer marks_;
    std::uint64_t capacity_ = 0;
    std::array<wgpu::Buffer, kMarkLevels> levels_;
    std::array<wgpu::BindGroup, kMarkLevels> groups_;
    std::array<Map, 2> maps_;
    std::array<wgpu::Texture, 2> placeholderTextures_;
    std::array<wgpu::TextureView, 2> placeholders_;
    std::uint32_t storeys_ = 0;
    PackedMarks packed_;
    glm::vec4 lane_{0.0f}, bounds_{0.0f};
    ContactMarksStats stats_;
};

} // namespace avgen::rendering
