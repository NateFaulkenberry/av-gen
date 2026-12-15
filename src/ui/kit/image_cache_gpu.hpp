#pragma once

// The image cache's GPU half (ADR-2360): one RGBA8 texture the cache's atlas lives in, written in place.

#include "ui/kit/image_cache.hpp"

#include <memory>

namespace avgen::gpu {
class Context;
} // namespace avgen::gpu

namespace avgen::ui::kit {

// A sink over the device and queue of `context`, which outlives it.
[[nodiscard]] std::unique_ptr<TextureSink> makeGpuTextureSink(gpu::Context& context);

// ADR-2730: the clip player's textures. A texture is the size of one clip; ImGui keeps a bind group for every texture id it
// has drawn, so a texture freed and another made at the same address would show the wrong picture. The pool therefore
// never frees a texture while the pool lives: a finished sink hands its texture back and the next clip of that size
// takes it.
class GpuTexturePool {
public:
    virtual ~GpuTexturePool() = default;
    [[nodiscard]] virtual std::unique_ptr<TextureSink> acquire() = 0;
};
[[nodiscard]] std::shared_ptr<GpuTexturePool> makeGpuTexturePool(gpu::Context& context);

} // namespace avgen::ui::kit
