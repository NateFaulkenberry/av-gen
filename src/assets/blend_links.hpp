#pragma once

// The files a Blender file names: linked libraries, images, caches (ADR-3385). Blender writes a .blend as zstd frames (or
// uncompressed); this reads it as a stream, without Blender, and returns every text in it that ends in a file extension we
// know. It is a superset of the links -- a name in a script inside the file counts too -- which is what a caller that must
// not lose a linked file wants.
//
// It also returns the names of the objects, meshes and collections in the file, each behind `kBlendThing`, so that a caller
// can tell whether a model can still be made from it.

#include "core/error.hpp"

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::assets {

inline constexpr std::string_view kBlendThing = "thing:";
// Errors: cannot open or read, not a Blender file, damaged compression.
// `stop` is asked between the parts of a large file; once true the read fails.
[[nodiscard]] Result<std::vector<std::string>> blendFileNames(const std::filesystem::path& file, const std::function<bool()>& stop = {});

} // namespace avgen::assets
