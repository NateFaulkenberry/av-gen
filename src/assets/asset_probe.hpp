#pragma once

// ADR-2441: the cheap tier of an asset. What a file is and what its header says, read without decoding the pixels,
// the PCM or the geometry: a few kilobytes of I/O per file, so `asset.get` may answer it on the host thread, during
// a show. Everything that decodes lives in asset_inspect.hpp and asset_preview.hpp, which run as CPU jobs.
//
// Pure functions over a path: no Engine, no registry, no session. Safe on any thread.

#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace avgen::assets {

// An image file's header: stb's `stbi_info` (PNG, JPEG, TGA, BMP, PSD, HDR) or the EXR header parse. A file neither
// can read is an error naming why, which is how WebP and a text file named .png are told from a real image.
struct ImageHeader {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    int channels = 0;
    int bitDepth = 8;   // 8, 16 (a 16-bit PNG, which the engine reads as 8), or 32 (float: Radiance, EXR)
    bool hdr = false;
    std::string container; // png, jpeg, tga, bmp, psd, hdr, exr (read from the bytes, not the name)
    struct ExrChannel {
        std::string name;
        std::string pixelType; // uint, half, float
    };
    std::vector<ExrChannel> exrChannels;
    bool exrTiled = false;
    bool exrMultipart = false;

    [[nodiscard]] nlohmann::json toJson() const;
};
[[nodiscard]] Result<ImageHeader> readImageHeader(const std::filesystem::path& path);

// An audio file's format from the container: miniaudio opens the decoder without decoding a sample.
struct AudioHeader {
    std::uint32_t sampleRate = 0;
    std::uint32_t channels = 0;
    std::string nativeFormat;      // u8, s16, s24, s32, f32
    std::uint64_t declaredFrames = 0; // 0: the container does not say (some MP3 streams)
    double declaredSeconds = 0.0;

    [[nodiscard]] nlohmann::json toJson() const;
};
[[nodiscard]] Result<AudioHeader> readAudioHeader(const std::filesystem::path& path);

// A glTF or GLB file's identity: the container, the generator, the extensions it uses and requires. For a GLB only
// the 12-byte header and the JSON chunk are read; the binary chunk never is.
struct ModelHeader {
    std::string container; // glb or gltf
    std::string generator;
    std::string version;
    std::vector<std::string> extensionsUsed;
    std::vector<std::string> extensionsRequired;

    [[nodiscard]] nlohmann::json toJson() const;
};
// The JSON document of a glTF/GLB (shared with the structure inspector). Fails on a file that is not one.
[[nodiscard]] Result<nlohmann::json> readGltfDocument(const std::filesystem::path& path, std::string* container = nullptr);
[[nodiscard]] Result<ModelHeader> readModelHeader(const std::filesystem::path& path);

// What this build can decode for an extension (lower case, with the dot): the catalogue lists more than that.
[[nodiscard]] bool extensionDecodable(const std::string& extension);

// The header for any asset type the catalogue knows ("model", "environment", "texture", "audio", "scene"):
// {header, headerError}. A header that fails to parse is not an error to the caller: `header` is null and
// `headerError` says why, so a UI can show a broken file. `scene` has no header.
struct ProbeResult {
    nlohmann::json header = nullptr;
    std::string headerError;
    bool decodable = true;
};
[[nodiscard]] ProbeResult probeAsset(const std::filesystem::path& file, const std::string& catalogType);

} // namespace avgen::assets
