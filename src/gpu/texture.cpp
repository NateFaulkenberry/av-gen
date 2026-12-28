#include "gpu/texture.hpp"

#include "assets/texture_compression.hpp"
#include "core/image_mips.hpp"
#include "gpu/context.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

namespace avgen::gpu {

namespace {

inline float srgbToLinear(std::uint8_t v) { return image::srgbToLinear8(v); }
inline std::uint8_t linearToSrgb(float c) { return image::linearToSrgb8(c); }

// The mip chain's box filter lives in core/image_mips.cpp (ADR-3124), shared with the compressed-texture encoder.
std::vector<std::uint8_t> downsample8(const std::vector<std::uint8_t>& src, std::uint32_t w, std::uint32_t h,
                                      std::uint32_t dw, std::uint32_t dh, bool srgb) {
    return image::downsampleRgba8(src, w, h, dw, dh, srgb);
}

std::vector<std::uint8_t> downsampleF(const std::vector<std::uint8_t>& src, std::uint32_t w, std::uint32_t h,
                                      std::uint32_t dw, std::uint32_t dh) {
    std::vector<std::uint8_t> dst(static_cast<std::size_t>(dw) * dh * 16);
    const float* in = reinterpret_cast<const float*>(src.data());
    float* out = reinterpret_cast<float*>(dst.data());
    for (std::uint32_t y = 0; y < dh; ++y) {
        for (std::uint32_t x = 0; x < dw; ++x) {
            float acc[4] = {0, 0, 0, 0};
            int n = 0;
            for (std::uint32_t sy = y * 2; sy < std::min(y * 2 + 2, h); ++sy) {
                for (std::uint32_t sx = x * 2; sx < std::min(x * 2 + 2, w); ++sx) {
                    const float* p = in + (static_cast<std::size_t>(sy) * w + sx) * 4;
                    for (int c = 0; c < 4; ++c) {
                        acc[c] += p[c];
                    }
                    ++n;
                }
            }
            float* q = out + (static_cast<std::size_t>(y) * dw + x) * 4;
            for (int c = 0; c < 4; ++c) {
                q[c] = acc[c] / static_cast<float>(std::max(n, 1));
            }
        }
    }
    return dst;
}

void writeLevel(Context& context, const wgpu::Texture& texture, std::uint32_t level, std::uint32_t w, std::uint32_t h,
                std::uint32_t bytesPerPixel, const std::vector<std::uint8_t>& pixels, std::uint32_t layer = 0) {
    wgpu::TexelCopyTextureInfo dst{};
    dst.texture = texture;
    dst.mipLevel = level;
    dst.origin = {0, 0, layer};
    wgpu::TexelCopyBufferLayout layout{};
    layout.bytesPerRow = w * bytesPerPixel;
    layout.rowsPerImage = h;
    wgpu::Extent3D extent{w, h, 1};
    context.queue().WriteTexture(&dst, pixels.data(), pixels.size(), &layout, &extent);
}

// ADR-1642: a bilinear resample of 8-bit RGBA to (dw, dh), in linear light for sRGB data (texel centres aligned).
std::vector<std::uint8_t> resample8(const std::vector<std::uint8_t>& src, std::uint32_t w, std::uint32_t h,
                                    std::uint32_t dw, std::uint32_t dh, bool srgb) {
    std::vector<std::uint8_t> dst(static_cast<std::size_t>(dw) * dh * 4);
    const auto at = [&](std::uint32_t x, std::uint32_t y, int c) {
        const std::uint8_t v = src[(static_cast<std::size_t>(y) * w + x) * 4 + static_cast<std::size_t>(c)];
        return srgb && c < 3 ? srgbToLinear(v) : static_cast<float>(v) / 255.0f;
    };
    for (std::uint32_t y = 0; y < dh; ++y) {
        const float sy = std::clamp((static_cast<float>(y) + 0.5f) * static_cast<float>(h) / static_cast<float>(dh) - 0.5f,
                                    0.0f, static_cast<float>(h - 1));
        const auto y0 = static_cast<std::uint32_t>(sy);
        const std::uint32_t y1 = std::min(y0 + 1, h - 1);
        const float fy = sy - static_cast<float>(y0);
        for (std::uint32_t x = 0; x < dw; ++x) {
            const float sx = std::clamp((static_cast<float>(x) + 0.5f) * static_cast<float>(w) / static_cast<float>(dw) -
                                            0.5f,
                                        0.0f, static_cast<float>(w - 1));
            const auto x0 = static_cast<std::uint32_t>(sx);
            const std::uint32_t x1 = std::min(x0 + 1, w - 1);
            const float fx = sx - static_cast<float>(x0);
            std::uint8_t* q = dst.data() + (static_cast<std::size_t>(y) * dw + x) * 4;
            for (int c = 0; c < 4; ++c) {
                const float v = (at(x0, y0, c) * (1.0f - fx) + at(x1, y0, c) * fx) * (1.0f - fy) +
                                (at(x0, y1, c) * (1.0f - fx) + at(x1, y1, c) * fx) * fy;
                q[c] = srgb && c < 3 ? linearToSrgb(v)
                                     : static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
            }
        }
    }
    return dst;
}

} // namespace

Result<GpuTexture> uploadTextureArray(Context& context, const std::vector<const scene::TextureData*>& layers, bool srgb,
                                      const std::array<std::uint8_t, 4>& fill, const char* label) {
    std::uint32_t width = 1;
    std::uint32_t height = 1;
    for (const scene::TextureData* layer : layers) {
        if (layer == nullptr || !layer->valid() || layer->isHdr()) {
            return fail("texture array '{}': layer '{}' is not an 8-bit image", label,
                        layer != nullptr ? layer->name : std::string("(null)"));
        }
        width = std::max(width, layer->width);
        height = std::max(height, layer->height);
    }
    width = std::min(width, 4096u);
    height = std::min(height, 4096u);
    const auto count = static_cast<std::uint32_t>(std::max<std::size_t>(layers.size(), 1));
    GpuTexture out;
    out.width = width;
    out.height = height;
    out.format = srgb ? wgpu::TextureFormat::RGBA8UnormSrgb : wgpu::TextureFormat::RGBA8Unorm;
    out.mipLevels = mipLevelCount(width, height);
    wgpu::TextureDescriptor desc{};
    desc.label = label;
    desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
    desc.dimension = wgpu::TextureDimension::e2D;
    desc.size = {width, height, count};
    desc.format = out.format;
    desc.mipLevelCount = out.mipLevels;
    out.texture = context.device().CreateTexture(&desc);
    if (!out.texture) {
        return fail("failed to create texture array '{}'", label);
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        std::vector<std::uint8_t> level;
        if (layers.empty()) {
            level.assign(static_cast<std::size_t>(width) * height * 4, 0);
            for (std::size_t p = 0; p < level.size(); p += 4) {
                std::copy(fill.begin(), fill.end(), level.begin() + static_cast<std::ptrdiff_t>(p));
            }
        } else {
            const scene::TextureData& src = *layers[i];
            level = src.width == width && src.height == height
                        ? src.data
                        : resample8(src.data, src.width, src.height, width, height, srgb);
        }
        std::uint32_t w = width;
        std::uint32_t h = height;
        writeLevel(context, out.texture, 0, w, h, 4, level, i);
        for (std::uint32_t mip = 1; mip < out.mipLevels; ++mip) {
            const std::uint32_t dw = std::max(1u, w / 2);
            const std::uint32_t dh = std::max(1u, h / 2);
            level = downsample8(level, w, h, dw, dh, srgb);
            w = dw;
            h = dh;
            writeLevel(context, out.texture, mip, w, h, 4, level, i);
        }
    }
    wgpu::TextureViewDescriptor viewDesc{};
    viewDesc.label = label;
    viewDesc.dimension = wgpu::TextureViewDimension::e2DArray;
    viewDesc.mipLevelCount = out.mipLevels;
    viewDesc.arrayLayerCount = count;
    out.view = out.texture.CreateView(&viewDesc);
    return out;
}

float srgbToLinear8(std::uint8_t value) { return srgbToLinear(value); }

std::uint32_t mipLevelCount(std::uint32_t width, std::uint32_t height) {
    std::uint32_t levels = 1;
    std::uint32_t size = std::max(width, height);
    while (size > 1) {
        size /= 2;
        ++levels;
    }
    return levels;
}

wgpu::TextureFormat toWgpuFormat(scene::TextureFormat format) {
    switch (format) {
    case scene::TextureFormat::Rgba8Srgb: return wgpu::TextureFormat::RGBA8UnormSrgb;
    case scene::TextureFormat::Rgba32Float: return wgpu::TextureFormat::RGBA32Float;
    case scene::TextureFormat::Rgba8Unorm:
    default: return wgpu::TextureFormat::RGBA8Unorm;
    }
}

Result<GpuTexture> uploadTexture(Context& context, const scene::TextureData& data, bool mips,
                                 const std::vector<std::vector<std::uint8_t>>* chain) {
    if (!data.valid()) {
        return fail("texture '{}' is invalid ({}x{}, {} bytes)", data.name, data.width, data.height, data.data.size());
    }
    GpuTexture out;
    out.width = data.width;
    out.height = data.height;
    out.format = toWgpuFormat(data.format);
    out.mipLevels = mips ? mipLevelCount(data.width, data.height) : 1;
    const bool isFloat = data.isHdr();
    const std::uint32_t bpp = isFloat ? 16 : 4;

    wgpu::TextureDescriptor desc{};
    desc.label = data.name.c_str();
    desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
    desc.dimension = wgpu::TextureDimension::e2D;
    desc.size = {data.width, data.height, 1};
    desc.format = out.format;
    desc.mipLevelCount = out.mipLevels;
    out.texture = context.device().CreateTexture(&desc);
    if (!out.texture) {
        return fail("failed to create texture '{}'", data.name);
    }

    std::uint32_t w = data.width;
    std::uint32_t h = data.height;
    writeLevel(context, out.texture, 0, w, h, bpp, data.data);
    const bool built = chain != nullptr && !isFloat && chain->size() + 1 >= out.mipLevels;
    std::vector<std::uint8_t> level;
    for (std::uint32_t mip = 1; mip < out.mipLevels; ++mip) {
        const std::uint32_t dw = std::max(1u, w / 2);
        const std::uint32_t dh = std::max(1u, h / 2);
        if (!built) {
            const std::vector<std::uint8_t>& above = mip == 1 ? data.data : level;
            level = isFloat ? downsampleF(above, w, h, dw, dh)
                            : downsample8(above, w, h, dw, dh, data.format == scene::TextureFormat::Rgba8Srgb);
        }
        w = dw;
        h = dh;
        writeLevel(context, out.texture, mip, w, h, bpp, built ? (*chain)[mip - 1] : level);
    }
    wgpu::TextureViewDescriptor viewDesc{};
    viewDesc.label = data.name.c_str();
    viewDesc.dimension = wgpu::TextureViewDimension::e2D;
    viewDesc.mipLevelCount = out.mipLevels;
    out.view = out.texture.CreateView(&viewDesc);
    return out;
}

namespace {

void writeCompressedLevel(Context& context, const wgpu::Texture& texture, std::uint32_t level, std::uint32_t w,
                          std::uint32_t h, const std::vector<std::uint8_t>& blocks, std::uint32_t layer) {
    // WebGPU copies a compressed level by its physical size: whole blocks, so a 2x2 level is copied as one 4x4 block.
    const std::uint32_t bx = assets::astcBlocksAcross(w);
    const std::uint32_t by = assets::astcBlocksAcross(h);
    wgpu::TexelCopyTextureInfo dst{};
    dst.texture = texture;
    dst.mipLevel = level;
    dst.origin = {0, 0, layer};
    wgpu::TexelCopyBufferLayout layout{};
    layout.bytesPerRow = bx * assets::kAstcBlockBytes;
    layout.rowsPerImage = by;
    wgpu::Extent3D extent{bx * assets::kAstcBlockSize, by * assets::kAstcBlockSize, 1};
    context.queue().WriteTexture(&dst, blocks.data(), blocks.size(), &layout, &extent);
}

Result<GpuTexture> uploadCompressed(Context& context, const std::vector<const assets::CompressedTexture*>& layers,
                                    bool array, const char* label) {
    if (!context.capabilities().textureCompressionAstc) {
        return fail("compressed texture '{}': the device has no ASTC", label);
    }
    if (layers.empty() || layers.front() == nullptr) {
        return fail("compressed texture '{}': no layers", label);
    }
    const assets::CompressedTexture& first = *layers.front();
    if (first.width == 0 || first.height == 0 || first.width % assets::kAstcBlockSize != 0 ||
        first.height % assets::kAstcBlockSize != 0 || first.levels.empty()) {
        return fail("compressed texture '{}': {}x{} is not block-aligned", label, first.width, first.height);
    }
    for (const assets::CompressedTexture* t : layers) {
        if (t == nullptr || t->width != first.width || t->height != first.height || t->srgb != first.srgb ||
            t->levels.size() != first.levels.size()) {
            return fail("compressed texture '{}': layers differ", label);
        }
        for (std::uint32_t i = 0; i < t->levels.size(); ++i) {
            if (t->levels[i].size() !=
                assets::astcLevelBytes(std::max(1u, t->width >> i), std::max(1u, t->height >> i))) {
                return fail("compressed texture '{}': level {} has the wrong size", label, i);
            }
        }
    }
    const auto count = static_cast<std::uint32_t>(layers.size());
    GpuTexture out;
    out.width = first.width;
    out.height = first.height;
    out.format = first.srgb ? wgpu::TextureFormat::ASTC4x4UnormSrgb : wgpu::TextureFormat::ASTC4x4Unorm;
    out.mipLevels = first.levelCount();
    wgpu::TextureDescriptor desc{};
    desc.label = label;
    desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
    desc.dimension = wgpu::TextureDimension::e2D;
    desc.size = {first.width, first.height, count};
    desc.format = out.format;
    desc.mipLevelCount = out.mipLevels;
    out.texture = context.device().CreateTexture(&desc);
    if (!out.texture) {
        return fail("failed to create compressed texture '{}'", label);
    }
    for (std::uint32_t layer = 0; layer < count; ++layer) {
        for (std::uint32_t i = 0; i < out.mipLevels; ++i) {
            writeCompressedLevel(context, out.texture, i, std::max(1u, first.width >> i), std::max(1u, first.height >> i),
                                 layers[layer]->levels[i], layer);
        }
    }
    wgpu::TextureViewDescriptor viewDesc{};
    viewDesc.label = label;
    viewDesc.dimension = array ? wgpu::TextureViewDimension::e2DArray : wgpu::TextureViewDimension::e2D;
    viewDesc.mipLevelCount = out.mipLevels;
    viewDesc.arrayLayerCount = count;
    out.view = out.texture.CreateView(&viewDesc);
    return out;
}

} // namespace

Result<GpuTexture> uploadCompressedTexture(Context& context, const assets::CompressedTexture& texture, const char* label) {
    return uploadCompressed(context, {&texture}, false, label);
}

Result<GpuTexture> uploadCompressedTextureArray(Context& context, const std::vector<const assets::CompressedTexture*>& layers,
                                                const char* label) {
    return uploadCompressed(context, layers, true, label);
}

std::uint64_t textureBytes(wgpu::TextureFormat format, std::uint32_t width, std::uint32_t height, std::uint32_t mipLevels,
                           std::uint32_t layers) {
    std::uint64_t total = 0;
    for (std::uint32_t i = 0; i < mipLevels; ++i) {
        const std::uint32_t w = std::max(1u, width >> i);
        const std::uint32_t h = std::max(1u, height >> i);
        switch (format) {
        case wgpu::TextureFormat::RGBA8Unorm:
        case wgpu::TextureFormat::RGBA8UnormSrgb: total += static_cast<std::uint64_t>(w) * h * 4; break;
        case wgpu::TextureFormat::RGBA16Float: total += static_cast<std::uint64_t>(w) * h * 8; break;
        case wgpu::TextureFormat::RGBA32Float: total += static_cast<std::uint64_t>(w) * h * 16; break;
        case wgpu::TextureFormat::ASTC4x4Unorm:
        case wgpu::TextureFormat::ASTC4x4UnormSrgb: total += assets::astcLevelBytes(w, h); break;
        default: return 0;
        }
    }
    return total * layers;
}

std::uint16_t floatToHalf(float value) {
    std::uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    const std::uint32_t sign = (bits >> 16) & 0x8000u;
    std::int32_t exponent = static_cast<std::int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    std::uint32_t mantissa = bits & 0x7FFFFFu;
    if (((bits >> 23) & 0xFFu) == 0xFFu) { // inf / nan
        return static_cast<std::uint16_t>(sign | 0x7C00u | (mantissa ? 0x200u : 0u));
    }
    if (exponent >= 31) {
        return static_cast<std::uint16_t>(sign | 0x7C00u); // overflow -> inf
    }
    if (exponent <= 0) {
        if (exponent < -10) {
            return static_cast<std::uint16_t>(sign);
        }
        mantissa |= 0x800000u;
        const std::uint32_t shift = static_cast<std::uint32_t>(14 - exponent);
        std::uint32_t half = mantissa >> shift;
        const std::uint32_t rem = mantissa & ((1u << shift) - 1u);
        if (rem > (1u << (shift - 1)) || (rem == (1u << (shift - 1)) && (half & 1u))) {
            ++half;
        }
        return static_cast<std::uint16_t>(sign | half);
    }
    std::uint32_t half = (static_cast<std::uint32_t>(exponent) << 10) | (mantissa >> 13);
    const std::uint32_t rem = mantissa & 0x1FFFu;
    if (rem > 0x1000u || (rem == 0x1000u && (half & 1u))) {
        ++half; // may carry into the exponent, which is the correct rounding behaviour
    }
    return static_cast<std::uint16_t>(sign | half);
}

float halfToFloat(std::uint16_t half) {
    const std::uint32_t sign = static_cast<std::uint32_t>(half >> 15) << 31;
    const std::uint32_t exponent = (half >> 10) & 0x1Fu;
    std::uint32_t mantissa = half & 0x3FFu;
    std::uint32_t bits;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign; // signed zero
        } else {
            // Subnormal half: normalise by shifting until the implicit bit is at bit 10.
            std::uint32_t shift = 0;
            while ((mantissa & 0x400u) == 0) {
                mantissa <<= 1;
                ++shift;
            }
            mantissa &= 0x3FFu;
            bits = sign | ((113u - shift) << 23) | (mantissa << 13);
        }
    } else if (exponent == 31) {
        bits = sign | 0x7F800000u | (mantissa << 13); // inf / nan
    } else {
        bits = sign | ((exponent + 112u) << 23) | (mantissa << 13);
    }
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

void halfToFloatArray(const std::uint16_t* halves, float* out, std::size_t count) {
    static const std::vector<float> table = [] {
        std::vector<float> t(65536);
        for (std::uint32_t i = 0; i < 65536; ++i) {
            t[i] = halfToFloat(static_cast<std::uint16_t>(i));
        }
        return t;
    }();
    for (std::size_t i = 0; i < count; ++i) {
        out[i] = table[halves[i]];
    }
}

Result<GpuTexture> uploadTextureAsHalf(Context& context, const scene::TextureData& data, bool mips) {
    if (!data.valid() || !data.isHdr()) {
        return fail("uploadTextureAsHalf requires a valid Rgba32Float image ('{}')", data.name);
    }
    GpuTexture out;
    out.width = data.width;
    out.height = data.height;
    out.format = wgpu::TextureFormat::RGBA16Float;
    out.mipLevels = mips ? mipLevelCount(data.width, data.height) : 1;
    wgpu::TextureDescriptor desc{};
    desc.label = data.name.c_str();
    desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
    desc.dimension = wgpu::TextureDimension::e2D;
    desc.size = {data.width, data.height, 1};
    desc.format = out.format;
    desc.mipLevelCount = out.mipLevels;
    out.texture = context.device().CreateTexture(&desc);
    if (!out.texture) {
        return fail("failed to create half-float texture '{}'", data.name);
    }
    std::vector<std::uint8_t> level = data.data;
    std::uint32_t w = data.width;
    std::uint32_t h = data.height;
    auto upload = [&](std::uint32_t mip, std::uint32_t lw, std::uint32_t lh, const std::vector<std::uint8_t>& floats) {
        std::vector<std::uint8_t> halves(static_cast<std::size_t>(lw) * lh * 8);
        const float* in = reinterpret_cast<const float*>(floats.data());
        std::uint16_t* outHalf = reinterpret_cast<std::uint16_t*>(halves.data());
        // A real HDR sky's sun or moon disc runs past the half-float range -- Kloppenheim 02's
        // moon peaks at 1.0e5 at 4K -- and one +inf texel does not stay local: it survives
        // filtering, reaches the bloom pyramid and blackens a block of the frame hundreds of
        // pixels wide. Saturating costs nothing, because no tone map resolves 65504 from 1.0e5.
        constexpr float kHalfMax = 65504.0f;
        for (std::size_t i = 0; i < static_cast<std::size_t>(lw) * lh * 4; ++i) {
            const float v = in[i];
            outHalf[i] = floatToHalf(std::isnan(v) ? 0.0f : std::clamp(v, -kHalfMax, kHalfMax));
        }
        writeLevel(context, out.texture, mip, lw, lh, 8, halves);
    };
    upload(0, w, h, level);
    for (std::uint32_t mip = 1; mip < out.mipLevels; ++mip) {
        const std::uint32_t dw = std::max(1u, w / 2);
        const std::uint32_t dh = std::max(1u, h / 2);
        level = downsampleF(level, w, h, dw, dh);
        w = dw;
        h = dh;
        upload(mip, w, h, level);
    }
    wgpu::TextureViewDescriptor viewDesc{};
    viewDesc.label = data.name.c_str();
    viewDesc.dimension = wgpu::TextureViewDimension::e2D;
    viewDesc.mipLevelCount = out.mipLevels;
    out.view = out.texture.CreateView(&viewDesc);
    return out;
}

GpuTexture solidTexture(Context& context, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a, bool srgb,
                        const char* label) {
    scene::TextureData data;
    data.name = label;
    data.width = 1;
    data.height = 1;
    data.format = srgb ? scene::TextureFormat::Rgba8Srgb : scene::TextureFormat::Rgba8Unorm;
    data.data = {r, g, b, a};
    auto tex = uploadTexture(context, data, false);
    return tex ? *tex : GpuTexture{};
}

const wgpu::Sampler& SamplerCache::get(scene::WrapMode wrapU, scene::WrapMode wrapV, bool linear) {
    const std::uint32_t key = static_cast<std::uint32_t>(wrapU) | (static_cast<std::uint32_t>(wrapV) << 4) |
                              (linear ? 1u << 8 : 0u);
    if (auto it = samplers_.find(key); it != samplers_.end()) {
        return it->second;
    }
    auto toWgpu = [](scene::WrapMode m) {
        switch (m) {
        case scene::WrapMode::Clamp: return wgpu::AddressMode::ClampToEdge;
        case scene::WrapMode::Mirror: return wgpu::AddressMode::MirrorRepeat;
        default: return wgpu::AddressMode::Repeat;
        }
    };
    wgpu::SamplerDescriptor desc{};
    desc.label = "material-sampler";
    desc.addressModeU = toWgpu(wrapU);
    desc.addressModeV = toWgpu(wrapV);
    desc.addressModeW = wgpu::AddressMode::Repeat;
    desc.magFilter = linear ? wgpu::FilterMode::Linear : wgpu::FilterMode::Nearest;
    desc.minFilter = linear ? wgpu::FilterMode::Linear : wgpu::FilterMode::Nearest;
    desc.mipmapFilter = linear ? wgpu::MipmapFilterMode::Linear : wgpu::MipmapFilterMode::Nearest;
    desc.maxAnisotropy = linear ? static_cast<std::uint16_t>(maxAnisotropy_) : 1;
    return samplers_.emplace(key, context_.device().CreateSampler(&desc)).first->second;
}

bool SamplerCache::setMaxAnisotropy(std::uint32_t anisotropy) {
    const std::uint32_t clamped = std::clamp<std::uint32_t>(anisotropy, 1u, 16u);
    if (clamped == maxAnisotropy_) {
        return false;
    }
    maxAnisotropy_ = clamped;
    samplers_.clear();
    return true;
}

} // namespace avgen::gpu
