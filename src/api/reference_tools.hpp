#pragma once

// reference.fetch_image (ADR-3102): one image from the web into the open project's references/web/, with a
// <name>.source.json beside it saying where it came from. The fetching rules are assets/web_fetch.hpp's; this file
// adds what the bytes must be (an image the engine decodes, of a size it will decode) and how the file is named.
//
// reference.fetch_file (ADR-3102 amendment): the same for a model or an animation to adapt in Blender: a GLB, a binary
// FBX, a BVH, or a .zip of them unpacked into references/web/<name>/; the source note also keeps the page it was found
// on and the licence the agent stated.

#include <cstdint>
#include <expected>
#include <vector>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace avgen::api {

// The largest image accepted, per side and in all (a header that declares more is refused before any decode: a
// decompression bomb costs nothing). A Radiance HDR decodes to 16 bytes a pixel, so its total is smaller.
inline constexpr std::uint32_t kReferenceMaxSide = 16384;
inline constexpr std::uint64_t kReferenceMaxPixels = 8192ull * 8192ull;
inline constexpr std::uint64_t kReferenceMaxHdrPixels = 8192ull * 4096ull;

// The file name (without extension) a fetched image is saved under. `given` when there is one: one plain name, no
// folder separators, not only dots, not starting with a dot, at most 80 characters, letters, digits, spaces and
// - _ ( ) . only; an extension it carries is dropped (the bytes decide the extension). Without one, the last part of
// the URL's path, cleaned to those characters, or "image". The error says what is wrong with `given`.
[[nodiscard]] std::expected<std::string, std::string> referenceBaseName(const std::optional<std::string>& given,
                                                                       const std::string& url);

// `<folder>/<base>.<ext>` and `<folder>/<base>.source.json`, or with -2, -3 ... when either name is taken. Both are
// created empty and exclusively here (O_EXCL, never through a link), so nothing is ever overwritten; the caller fills
// them. The error when no name is free after 999 tries or a file cannot be made.
struct ReservedNames {
    std::filesystem::path image;
    std::filesystem::path source;
};
[[nodiscard]] std::expected<ReservedNames, std::string> reserveReferenceNames(const std::filesystem::path& folder,
                                                                              const std::string& base,
                                                                              const std::string& extension);

// ---- reference.fetch_file ----

// What a fetched model or animation file is, from its bytes only: "glb" (glTF 2.0 binary, its length and JSON chunk
// consistent, every buffer and image inside the file), "fbx" (binary FBX 7.1 or later, what Blender imports), "bvh"
// (a motion-capture text: HIERARCHY ... MOTION, ASCII only) or "zip". The error says what the file is instead and
// what to look for.
[[nodiscard]] std::expected<std::string, std::string> modelFileFormat(std::span<const std::uint8_t> bytes);

// The name a fetched file is saved under: referenceBaseName's rules, with .glb .gltf .fbx .bvh .zip dropped, and
// "download" when the URL gives nothing.
[[nodiscard]] std::expected<std::string, std::string> referenceFileBaseName(const std::optional<std::string>& given,
                                                                           const std::string& url);

// What a fetched .zip is unpacked with: tighter than an attachment's (assets/archive_extract.hpp), and only the files a
// model or animation needs are kept.
inline constexpr std::uint64_t kFetchZipMaxTotal = 500ull << 20;
inline constexpr std::uint64_t kFetchZipMaxFile = 200ull << 20;
inline constexpr std::size_t kFetchZipMaxEntries = 2000;

// ---- reference.fetch_texture_set ----
//
// A CC0 texture set from Poly Haven or ambientCG into references/textures/<name>/ (with references/textures/<name>.source.json
// beside it): the fallback when the person's material library and a procedural Designer graph do not fit. Only these
// sites, on every hop of every redirect.
inline const std::vector<std::string> kTextureSetHosts{"polyhaven.com", "dl.polyhaven.org", "ambientcg.com"};
inline constexpr std::size_t kTextureSetMaxUrls = 12;
// What is unpacked from a texture set's .zip: past these the archive is refused.
inline constexpr std::uint64_t kTextureZipMaxTotal = 600ull << 20;
inline constexpr std::uint64_t kTextureZipMaxFile = 200ull << 20;
inline constexpr std::size_t kTextureZipMaxEntries = 200;

// What one file of a texture set is, from its name: the role ("baseColor", "normal", "ao", "roughness", "metalness",
// "height", "orm" for a packed AO/roughness/metalness map such as Poly Haven's ARM, "opacity", "emissive", or "other")
// and, for a normal map, its convention ("opengl", "directx", or "unknown" when the name does not say). AV Gen reads
// OpenGL (Y+) normals.
struct TextureMapKind {
    std::string role;
    std::string convention;
};
[[nodiscard]] TextureMapKind classifyTextureMap(std::string_view fileName);

} // namespace avgen::api
