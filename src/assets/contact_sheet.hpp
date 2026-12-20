#pragma once

// A contact sheet: several small images on one picture, for the owner to see at a glance (a material's maps, a
// reference board). CPU only, no GPU, no new dependency.

#include "scene/scene.hpp"

#include <cstdint>
#include <vector>

namespace avgen::assets {

// `cell` pixels square per tile (each image is scaled to fit and centred), `columns` tiles a row, `gap` pixels between
// and around them, on a dark ground. HDR images are clamped to 0..1. Returns an RGBA8 image; empty (0 x 0) for no tiles.
[[nodiscard]] scene::TextureData contactSheet(const std::vector<const scene::TextureData*>& tiles, std::uint32_t cell,
                                              std::uint32_t columns, std::uint32_t gap = 6);

// A square tile of a material seen as a lit flat plane: `baseColor` (sRGB) shaded by the tangent-space `normal` map
// (OpenGL convention, may be null for a flat surface) lit from the upper left, `cell` pixels a side. Cheap, and not a
// render: it says whether the maps read as the surface they should.
[[nodiscard]] scene::TextureData litPlane(const scene::TextureData& baseColor, const scene::TextureData* normal,
                                          std::uint32_t cell);

} // namespace avgen::assets
