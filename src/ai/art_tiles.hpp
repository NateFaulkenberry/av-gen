#pragma once

// ADR-3368: the art lane's repeating-material helpers for Blender. `avgen_tile` gives a script noise, scratches and block
// geometry that wrap at the edges of a square tile, bakes real geometry to it, and writes the maps under the names and
// conventions `material.set_textures` and the glTF import read; `avgen_tile_check` reads maps back and says what is wrong
// with them. Kept apart from the prelude itself (art_lane.cpp), which only includes this text. The tiling-materials skill
// describes them.

#include <string>

namespace avgen::ai {

// The helpers' Python source, ending in a newline. It writes only under the prelude's AVGEN_ART and AVGEN_PREVIEW.
[[nodiscard]] const std::string& tileBlenderHelpers();

} // namespace avgen::ai
