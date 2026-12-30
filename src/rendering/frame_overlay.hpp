#pragma once

// The one hook the 3D renderer offers the 2D composition (ADR-083).
//
// SceneRenderer calls this once per frame, after the tone map has written the target and before
// the frame timeline is resolved. It is deliberately the whole of the coupling between the two
// systems: the renderer knows that something may draw over the finished picture, and nothing more.
// Whatever draws there knows nothing about the scene, which is what will let the base image become
// a video, a still or another composition without either side changing.

#include "gpu/render_target.hpp"

#include <webgpu/webgpu_cpp.h>

#include <cstdint>

namespace avgen::gpu {
class TransientPool;
struct TransientTexture;
} // namespace avgen::gpu

namespace avgen::rendering {

// ADR-3394: the shader layers that redraw one layer of the overlay. The overlay asks about each layer it is about to draw;
// for one that is affected it draws that layer alone into a texture, has it redrawn, and puts the result where the layer
// was. It never learns that they are shaders, nor they what kind of layer they are given.
class OverlayEffects {
public:
    virtual ~OverlayEffects() = default;
    [[nodiscard]] virtual bool affects(std::uint32_t layer) const = 0;
    // `picture`: RGBA16F, display colours multiplied by alpha. Takes it, and returns what to draw in its place (the caller
    // gives that back to the pool).
    virtual gpu::TransientTexture run(wgpu::CommandEncoder& encoder, std::uint32_t layer, gpu::TransientTexture picture) = 0;
    [[nodiscard]] virtual gpu::TransientPool& pool() = 0;
};

class FrameOverlay {
public:
    virtual ~FrameOverlay() = default;
    // Appends passes that load `target` and blend into it. Must not clear it. `effects` is null when there are none.
    virtual void encodeOverlay(wgpu::CommandEncoder& encoder, const gpu::TargetView& target, OverlayEffects* effects = nullptr) = 0;
};

} // namespace avgen::rendering
