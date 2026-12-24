#pragma once
// ADR-3235: where the contact map lies and what is drawn in it. No GPU in here (rendering/contact_map.hpp has that).

#include "contact/press.hpp"

#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

namespace avgen::rendering {

inline constexpr float kContactMapMetres = 160.0f;
inline constexpr std::uint32_t kContactMapSize = 1024;
inline constexpr float kContactMapTexel = kContactMapMetres / static_cast<float>(kContactMapSize); // a binary fraction

// The map's middle: the camera's xz on a whole texel, so that a texel is the same piece of ground wherever the camera
// goes and what is drawn in it does not change as the camera moves.
[[nodiscard]] inline glm::vec2 contactMapCentre(const glm::vec3& camera) {
    return {std::round(camera.x / kContactMapTexel) * kContactMapTexel, std::round(camera.z / kContactMapTexel) * kContactMapTexel};
}

// The presses near enough to matter, weakened to nothing before the map's edge, by distance from the camera itself.
// Both frames' presses go through this with this frame's camera: a cut or a moving camera is not a plant moving.
inline constexpr float kContactMapFadeFrom = 58.0f; // metres from the camera
inline constexpr float kContactMapFadeTo = 72.0f;   // eight short of the edge: a press can be as wide as a craft
inline void contactMapPresses(std::span<const contact::Press> presses, const glm::vec3& camera, std::vector<contact::Press>& out) {
    out.clear();
    for (const contact::Press& p : presses) {
        const float d = glm::length(p.at - glm::vec2(camera.x, camera.z));
        if (d < kContactMapFadeTo) {
            out.push_back(p);
            out.back().amount *= 1.0f - glm::smoothstep(kContactMapFadeFrom, kContactMapFadeTo, d);
        }
    }
}

} // namespace avgen::rendering
