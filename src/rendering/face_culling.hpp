#pragma once

// ADR-3365: which faces of a mesh are drawn, asked in one place by the colour pass, the depth prepass and the depth
// lay-down of the refractive surfaces, so no pass can lay down the depth of a face that another then leaves undrawn.
//
// A mirrored transform (negative determinant) turns every triangle's winding over, so with one front-face rule for the
// whole renderer its outside would be culled and its inside drawn. glTF 2.0 (3.7.4) asks the winding to follow the
// determinant's sign. Here the index buffer follows it: a mirrored draw binds the same triangles with two corners
// exchanged. That keeps every pipeline as it is and gives the shaders the right `front_facing` too.

#include "scene/scene_types.hpp"

#include <glm/glm.hpp>

#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace avgen::rendering {

// Whether an entity's back faces are left out. `drawnOpaque`: a blended glass that refracts, drawn as the opaque glass
// it is. `clipped`: an effect cuts holes in it, through which its inside shows.
[[nodiscard]] inline bool cullsBackFaces(const scene::Material& m, bool clipped, bool drawnOpaque = false) {
    if (m.alphaMode == scene::AlphaMode::Blend && !drawnOpaque) {
        return false;
    }
    return !m.doubleSided && !clipped;
}

[[nodiscard]] inline bool mirrors(const glm::mat4& m) {
    return glm::determinant(glm::mat3(m)) < 0.0f;
}

[[nodiscard]] inline std::vector<std::uint32_t> mirroredWinding(std::span<const std::uint32_t> indices) {
    std::vector<std::uint32_t> out(indices.begin(), indices.end());
    for (std::size_t t = 0; t + 2 < out.size(); t += 3) {
        std::swap(out[t + 1], out[t + 2]);
    }
    return out;
}

} // namespace avgen::rendering
