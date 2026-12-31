#pragma once

// Image decode/encode through stb_image / stb_image_write (ADR-005). 8-bit files decode to
// RGBA8 (tagged sRGB or linear by the caller); Radiance .hdr decodes to RGBA32Float.

#include "core/error.hpp"
#include "scene/scene.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace avgen::world {
struct HeightImage;
}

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

// ADR-3102: what a buffer of bytes from outside (a fetched file) is, read from its first bytes only: "png", "jpeg", "hdr"
// (the containers the engine decodes from memory), or the name of a known other one ("webp", "tiff", "gif", "bmp",
// "exr", "svg", "html", "pdf", "zip", "psd"), or empty for anything else. Never from a name or a server's word.
[[nodiscard]] std::string sniffImageContainer(std::span<const std::uint8_t> bytes);
// The pixel size an image's header declares, read by the engine's decoder without decoding the pixels (so a header
// that declares an enormous image costs nothing to refuse). PNG, JPEG and Radiance HDR.
struct ImageSize {
    std::string container;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool hdr = false;
};
Result<ImageSize> imageSizeFromMemory(std::span<const std::uint8_t> bytes);

// PNG, 8-bit RGBA. `rgba` must hold width * height * 4 bytes.
Result<void> writePng(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height,
                      std::span<const std::uint8_t> rgba);
Result<std::vector<std::uint8_t>> encodePng(std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> rgba);

// JPEG from 8-bit RGBA (alpha ignored); `quality` 1 to 100.
Result<void> writeJpeg(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height,
                       std::span<const std::uint8_t> rgba, int quality);

// Radiance HDR, float RGBA (alpha ignored). `rgba` must hold width * height * 4 floats.
Result<void> writeHdr(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height,
                      std::span<const float> rgba);

// A terrain height image: one greyscale channel read as 0..1 over the whole world extent (world::HeightImage). A PNG is
// read at its full depth (a 16-bit PNG keeps its 65,536 steps: 9 mm over 600 m); an 8-bit PNG or JPEG is accepted and
// coarser; an EXR is read as its R channel, so a float file can carry the heights exactly. Values are not rescaled, they
// are clamped to 0..1. Row 0 is the north edge (-Z), column 0 the west edge (-X). At most 8192 x 8192.
Result<std::shared_ptr<const world::HeightImage>> loadHeightImage(const std::filesystem::path& path);

// Convenience accessors for TextureData.
std::span<const float> floatPixels(const scene::TextureData& texture); // empty unless Rgba32Float

} // namespace avgen::assets
