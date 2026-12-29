#pragma once

// GPU texture helpers: upload a scene::TextureData with a CPU-generated mip chain, samplers by
// (wrap, filter) key, and 1x1 defaults for absent material textures.

#include "core/error.hpp"
#include "scene/scene.hpp"

namespace avgen::assets {
struct CompressedTexture;
}

#include <webgpu/webgpu_cpp.h>

#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace avgen::gpu {

class Context;

struct GpuTexture {
    wgpu::Texture texture;
    wgpu::TextureView view;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t mipLevels = 1;
    wgpu::TextureFormat format = wgpu::TextureFormat::Undefined;
    [[nodiscard]] bool valid() const { return texture != nullptr; }
};

// Uploads with a full mip chain (box filter on the CPU; sRGB data is filtered in linear space).
// Rgba32Float textures get no mips unless `mips` is true.
// `chain`: the mip levels below level 0 when they were built already (`image::MipPrep`); else they are built here.
Result<GpuTexture> uploadTexture(Context& context, const scene::TextureData& data, bool mips = true,
                                 const std::vector<std::vector<std::uint8_t>>* chain = nullptr);

// ADR-1642: uploads 8-bit images as one 2D array with a full mip chain, RGBA8UnormSrgb when `srgb` (filtered in linear
// light) else RGBA8Unorm, viewed as a 2D array. Every layer takes the largest width and height among them (at most
// 4096); a smaller image is resampled up bilinearly. No images: one 1x1 layer of `fill`. A float image is refused.
Result<GpuTexture> uploadTextureArray(Context& context, const std::vector<const scene::TextureData*>& layers, bool srgb,
                                      const std::array<std::uint8_t, 4>& fill, const char* label);

// ADR-3124: uploads an ASTC 4x4 texture (every level it holds) as ASTC4x4UnormSrgb or ASTC4x4Unorm. Errors: the device
// was not given TextureCompressionASTC, a level of the wrong size.
Result<GpuTexture> uploadCompressedTexture(Context& context, const assets::CompressedTexture& texture, const char* label);
// The same as a 2D array, one layer each; every layer must have the same size, level count and colour space.
Result<GpuTexture> uploadCompressedTextureArray(Context& context, const std::vector<const assets::CompressedTexture*>& layers,
                                                const char* label);
// The bytes a texture of this format and size holds with `mipLevels` levels and `layers` layers (8-bit RGBA, RGBA16F,
// RGBA32F and ASTC 4x4; 0 for any other format). For the renderer's own count of what its material textures hold.
std::uint64_t textureBytes(wgpu::TextureFormat format, std::uint32_t width, std::uint32_t height, std::uint32_t mipLevels,
                           std::uint32_t layers = 1);

// Uploads an Rgba32Float image as RGBA16Float (filterable on every backend) with a mip chain.
Result<GpuTexture> uploadTextureAsHalf(Context& context, const scene::TextureData& data, bool mips = true);

// The sRGB transfer function's decode, for one 8-bit channel, through a 256-entry table. Exposed
// because the table is the whole of the mip chain's optimisation (ADR-481) and because a table
// with 256 entries is the one kind of fast path that can be proved exhaustively rather than
// argued about. Exact: `srgbToLinear8(v)` is the value `pow((v/255 + 0.055)/1.055, 2.4)` returns,
// not an approximation of it.
float srgbToLinear8(std::uint8_t value);

std::uint16_t floatToHalf(float value); // round to nearest even
float halfToFloat(std::uint16_t half);   // exact
// Converts `count` halves to floats through a 64K-entry table (exact; for whole images).
void halfToFloatArray(const std::uint16_t* halves, float* out, std::size_t count);

// Solid 1x1 texture of the given 8-bit colour (used for missing material textures).
GpuTexture solidTexture(Context& context, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a,
                        bool srgb, const char* label);

std::uint32_t mipLevelCount(std::uint32_t width, std::uint32_t height);
wgpu::TextureFormat toWgpuFormat(scene::TextureFormat format);

class SamplerCache {
public:
    explicit SamplerCache(Context& context) : context_(context) {}
    // Trilinear or nearest with the given wraps.
    const wgpu::Sampler& get(scene::WrapMode wrapU, scene::WrapMode wrapV, bool linear);
    const wgpu::Sampler& get(const scene::TextureRef& ref) { return get(ref.wrapU, ref.wrapV, ref.linearFilter); }
    // ADR-919: the anisotropic filtering every linear sampler is made with, clamped to 1..16 (the
    // WebGPU range). A change drops the cached samplers, and returns true so the caller can drop
    // whatever it built from them -- a bind group holding the old sampler keeps filtering at the
    // old anisotropy however this is set.
    bool setMaxAnisotropy(std::uint32_t anisotropy);
    [[nodiscard]] std::uint32_t maxAnisotropy() const { return maxAnisotropy_; }

private:
    Context& context_;
    std::unordered_map<std::uint32_t, wgpu::Sampler> samplers_;
    std::uint32_t maxAnisotropy_ = 8;
};

} // namespace avgen::gpu
