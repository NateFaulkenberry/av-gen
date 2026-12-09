#pragma once

// ADR-2444: asset previews, generated on the CPU and cached by content hash. A preview is render output, not asset
// metadata, so it never goes in the manifest or the catalogue: it is a PNG in a cache folder whose file name carries
// every input that could change it, so a cached file is never stale and nothing indexes the folder.
//
//   <cacheDir>/<sha256 of the source>-thumb-<w>x<h>-v<kPreviewVersion>.png
//
// Images and environments are downscaled (an HDR one tone-mapped). A model is drawn by a small software rasteriser
// over the engine's own load of it: flat-shaded triangles with the material's base colour, one fixed three-quarter
// view framed from the loaded bounds. It uses no GPU and no device. A lit, textured model thumbnail would need the
// renderer; that is designed (ADR-2444) as an ordinary render.capture job over a one-node project, under the machine
// GPU lock, and is not built here.

#include "assets/asset_inspect.hpp"

#include <cstdint>
#include <filesystem>
#include <string>

namespace avgen::assets {

inline constexpr int kPreviewVersion = 1; // bump when the drawing changes: old cache files simply stop matching

struct PreviewRequest {
    std::filesystem::path file;
    std::string type;                // model, environment, texture
    std::filesystem::path anchor;    // project folder, for the private registry
    std::filesystem::path cacheDir;  // created on demand
    std::uint32_t width = 128;       // the box the thumbnail fits in
    std::uint32_t height = 128;
    std::string sha256;              // the source's content hash, when the caller knows it (the manifest's); else computed
};

struct PreviewOutcome {
    std::filesystem::path path;
    std::string sourceSha256;
    std::string sha256; // of the PNG
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint64_t bytes = 0;
    bool cached = false;
    std::string method; // downscale, tonemapped downscale, software raster
    std::string error;
    bool cancelled = false;
};

[[nodiscard]] std::filesystem::path previewCachePath(const std::filesystem::path& cacheDir, const std::string& sourceSha256,
                                                     std::uint32_t width, std::uint32_t height);

// The cached file for a source whose hash is known, or an empty path. A lookup: no decode, no hashing of the source.
[[nodiscard]] std::filesystem::path findCachedPreview(const std::filesystem::path& cacheDir, const std::string& sourceSha256,
                                                      std::uint32_t width = 128, std::uint32_t height = 128);

[[nodiscard]] PreviewOutcome makePreview(const PreviewRequest& request, const InspectControl& control);

} // namespace avgen::assets
