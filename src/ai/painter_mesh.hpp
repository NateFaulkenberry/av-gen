#pragma once

// The model Painter is given (ADR-3457). Painter runs without a sandbox, and a model file can name others: an OBJ its
// material library, which names pictures. So Painter never opens the project's file. It gets one Studio wrote from it,
// which holds the shape and the names of its materials and nothing else.

#include "core/error.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {

struct PainterMesh {
    std::string obj;       // the clean model; names `library` as its material library
    std::string materials; // that library: each material by name, with no picture
    std::vector<std::string> names; // the materials, in order; Painter makes a texture set of each
};
// `library` is the file name the materials are written under. Fails for what is not an OBJ with faces. A material's name
// becomes letters, digits, '_' and '-' (the name of its maps' files); two that would be the same are told apart.
[[nodiscard]] Result<PainterMesh> cleanPainterMesh(std::string_view obj, std::string_view library);

} // namespace avgen::ai
