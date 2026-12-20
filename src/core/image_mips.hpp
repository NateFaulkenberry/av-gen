#pragma once

// The CPU mip chain for 8-bit RGBA images: a 2x box filter, colour filtered in linear light for sRGB data (alpha always
// linear). One implementation for both consumers -- the GPU upload (gpu/texture.cpp) and the compressed-texture encoder
// (assets/texture_compression.cpp, ADR-3124) -- so a compressed texture's mips are the uncompressed texture's mips,
// encoded, and the two cannot drift apart. Moved here unchanged from gpu/texture.cpp (ADR-481's table included).

#include <cstdint>
#include <vector>

namespace avgen::image {

// The sRGB transfer function's decode of one byte, through a 256-entry table (exact; see gpu::srgbToLinear8).
[[nodiscard]] float srgbToLinear8(std::uint8_t value);
// The encode, rounded to a byte (clamped to 0..1 first).
[[nodiscard]] std::uint8_t linearToSrgb8(float value);

// Downsamples an RGBA8 level (w x h) to (dw x dh) with a box filter over each 2x2 footprint (clipped at the edge).
[[nodiscard]] std::vector<std::uint8_t> downsampleRgba8(const std::vector<std::uint8_t>& src, std::uint32_t w,
                                                        std::uint32_t h, std::uint32_t dw, std::uint32_t dh, bool srgb);

// Levels 1.. of the full chain below `level0` (each max(1, size / 2)), down to 1x1. Level 0 is not copied.
[[nodiscard]] std::vector<std::vector<std::uint8_t>> mipChainRgba8(const std::vector<std::uint8_t>& level0,
                                                                   std::uint32_t width, std::uint32_t height,
                                                                   bool srgb);

} // namespace avgen::image
