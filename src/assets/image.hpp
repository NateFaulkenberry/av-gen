#pragma once

// Image decode/encode through stb_image / stb_image_write (ADR-005). 8-bit files decode to
// RGBA8 (tagged sRGB or linear by the caller); Radiance .hdr decodes to RGBA32Float.

#include "core/error.hpp"
#include "scene/scene.hpp"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace avgen::assets {

// srgb applies to 8-bit sources only (colour textures true, data textures false).
Result<scene::TextureData> loadImage(const std::filesystem::path& path, bool srgb);
Result<scene::TextureData> loadImageFromMemory(std::span<const std::uint8_t> bytes, bool srgb, std::string name);

// ADR-2396: what the engine's own decoder finds in an image file, read by decoding it (so a file the engine cannot
// load is an error, never a fact). `channels` is the source file's, `bitDepth` 8 for an LDR file and 32 for a float
// one, `hdr` true for Radiance and EXR.
struct ImageFacts {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    int channels = 0;
    int bitDepth = 8;
    bool hdr = false;
    std::string container; // png, jpeg, tga, hdr, exr
};
Result<ImageFacts> probeImage(const std::filesystem::path& path);

// PNG, 8-bit RGBA. `rgba` must hold width * height * 4 bytes.
Result<void> writePng(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height,
                      std::span<const std::uint8_t> rgba);
Result<std::vector<std::uint8_t>> encodePng(std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> rgba);

// Radiance HDR, float RGBA (alpha ignored). `rgba` must hold width * height * 4 floats.
Result<void> writeHdr(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height,
                      std::span<const float> rgba);

// Convenience accessors for TextureData.
std::span<const float> floatPixels(const scene::TextureData& texture); // empty unless Rgba32Float

} // namespace avgen::assets
