#pragma once

// reference.fetch_image (ADR-3102): one image from the web into the open project's references/web/, with a
// <name>.source.json beside it saying where it came from. The fetching rules are assets/web_fetch.hpp's; this file
// adds what the bytes must be (an image the engine decodes, of a size it will decode) and how the file is named.

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>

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

} // namespace avgen::api
