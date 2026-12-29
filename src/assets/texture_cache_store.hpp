#pragma once

// The folder prepared textures are kept in (ADR-3385; the files are ADR-3124's, texture_compression.hpp). It is one
// folder for every project, in the person's caches: a file is named by its content, so two projects with the same picture
// share it, and a project's own folder holds none. Two running copies of Studio may use it at once: a file appears whole
// (written beside and renamed), a reader that loses one simply prepares it again, and only one copy tidies at a time.

#include "core/error.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>

namespace avgen::assets {

inline constexpr std::uint64_t kTextureCacheMost = std::uint64_t{10} * 1000 * 1000 * 1000;

[[nodiscard]] std::filesystem::path sharedTextureCacheDir(const std::filesystem::path& cacheRoot); // <root>/textures; empty in, empty out

// Notes that a file was used now. The tidying goes by it; written at most once a day a file.
void noteTextureUsed(const std::filesystem::path& file);

// Removes the least recently used files until the folder holds at most nine tenths of `most`, when it holds more than
// `most`. Only files this cache writes are counted or removed. Does nothing while another copy tidies. Bytes removed.
[[nodiscard]] std::uint64_t trimTextureCache(const std::filesystem::path& dir, std::uint64_t most, const std::function<bool()>& stop = {});

// Moves what `<project>/.avgen/gpu-textures` holds into the shared folder and removes the project's folder. The caller
// makes sure no other copy of Studio uses the project: an older one still reads the project's folder. Anything in it that this cache
// did not write stays, and the folder with it. Errors: the shared folder cannot be written.
[[nodiscard]] Result<void> retireProjectTextureCache(const std::filesystem::path& project, const std::filesystem::path& shared,
                                                     const std::function<bool()>& stop = {});

} // namespace avgen::assets
