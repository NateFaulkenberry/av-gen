#pragma once

// ADR-3065: one decode per image content while a project loads.
//
// A glTF file decodes its own images, and the registry caches whole files, not the images inside them. Neon Dreams
// builds its city from thirty kit files that name the same five shared PNGs, so opening it decoded each of those PNGs
// about thirty times on the main thread (3.3 s of a 9 s open, measured). This cache is keyed on what the image IS --
// the SHA-256 of its encoded bytes, how it was read (from a file, or from bytes inside the glTF) and the colour space --
// never on a name, so two files with the same name and different pixels never share, and one picture reached under
// two paths decodes once. A miss decodes exactly as the loader always did, through the same call, so a hit hands back
// the very pixels a fresh decode would have.
//
// The registry owns one and empties it when a project's load ends (`AssetRegistry::releaseUnused`, `clear`): the
// decoded pixels are held for the length of a load, not for the session.

#include "core/error.hpp"
#include "scene/scene_types.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>

namespace avgen::assets {

class ImageDecodeCache {
public:
    using Decode = std::function<Result<scene::TextureData>()>;

    // An image read from a file. The file's hash is kept by path, size and modification time, so a file named by
    // thirty glTFs is read and hashed once; a changed file is hashed again. Falls back to `decode` uncached when the
    // file cannot be hashed.
    [[nodiscard]] Result<scene::TextureData> fromFile(const std::filesystem::path& file, bool srgb, const Decode& decode);
    // An image inside a glTF (a buffer view or a data URI): keyed on the SHA-256 of those bytes.
    [[nodiscard]] Result<scene::TextureData> fromBytes(std::span<const std::uint8_t> bytes, bool srgb,
                                                       const Decode& decode);

    void clear();
    [[nodiscard]] std::size_t size() const;
    // Decodes done and decodes saved since construction (or the last clear): what a test and the load log read.
    [[nodiscard]] std::size_t decodes() const;
    [[nodiscard]] std::size_t hits() const;

private:
    [[nodiscard]] Result<scene::TextureData> lookup(const std::string& key, const Decode& decode);

    struct FileHash {
        std::uintmax_t size = 0;
        std::filesystem::file_time_type written{};
        std::string sha256;
    };
    mutable std::mutex mutex_;
    std::map<std::string, std::shared_ptr<const scene::TextureData>> decoded_;
    std::map<std::string, FileHash> fileHashes_;
    std::size_t decodes_ = 0;
    std::size_t hits_ = 0;
};

} // namespace avgen::assets
