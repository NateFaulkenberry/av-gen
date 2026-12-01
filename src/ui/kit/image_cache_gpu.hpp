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

} // namespace avgen::ui::kit
