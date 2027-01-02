#pragma once

// ADR-3459: the projection's opening mixed into a picture, for the outputs that take a texture (Syphon, NDI, a project's
// own output windows). The same drawing as the projection window's layer, here on the calling thread: when that is held
// up, so is this picture.

#include "core/error.hpp"
#include "core/opening_art.hpp"

#include <webgpu/webgpu_cpp.h>

#include <cstdint>
#include <optional>
#include <vector>

namespace avgen::gpu {
class Context;
class ShaderLibrary;
} // namespace avgen::gpu

namespace avgen::rendering {

class OpeningMix {
public:
    OpeningMix(gpu::Context& context, gpu::ShaderLibrary& shaders) : context_(context), shaders_(shaders) {}

    struct Moment {
        double seconds = 0.0; // on the logo's clock
        double keep = 1.0;    // of the logo
        double shown = 0.0;   // of the scene
    };
    // `scene` (BGRA8Unorm) at that moment, as a texture of the same size and format. Submitted when it returns.
    [[nodiscard]] Result<wgpu::Texture> draw(const wgpu::Texture& scene, const Moment& moment);

private:
    [[nodiscard]] Result<void> build();
    [[nodiscard]] Result<void> resize(std::uint32_t width, std::uint32_t height);

    gpu::Context& context_;
    gpu::ShaderLibrary& shaders_;
    wgpu::BindGroupLayout layout_;
    wgpu::RenderPipeline pipeline_;
    wgpu::Buffer uniforms_;
    wgpu::Texture picture_;
    wgpu::Texture logo_;
    std::optional<core::OpeningArt> art_;
    std::vector<std::uint32_t> pixels_;
};

} // namespace avgen::rendering
