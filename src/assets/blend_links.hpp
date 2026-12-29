#pragma once

// The files a Blender file names: linked libraries, images, caches (ADR-3385). Blender writes a .blend as zstd frames (or
// uncompressed); this reads it as a stream, without Blender, and returns every text in it that ends in a file extension we
// know. It is a superset of the links -- a name in a script inside the file counts too -- which is what a caller that must
// not lose a linked file wants.

#include "core/error.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace avgen::assets {

// Errors: cannot open or read, not a Blender file, damaged compression.
[[nodiscard]] Result<std::vector<std::string>> blendFileNames(const std::filesystem::path& file);

} // namespace avgen::assets
