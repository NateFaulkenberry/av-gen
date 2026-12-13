#pragma once

// Volumetric lighting's scene block, `environment.volumetricLight` (ADR-2210/2211).
//
// It switches the froxel lighting on and says how far it carries the air. It does NOT redefine the air:
// density, height layer, colour, anisotropy, absorption and noise stay the environment's existing
// `volume*` / `fog*` controls -- ONE medium, read by the froxel, the march and the surface fog alike
// (ADR-2211). With it on, the froxel carries the environment's air from the eye out to `distance`, the
// march keeps only the placed media, and the surface fog takes over past `distance` under the same law.
//
// Every field is an ordinary parameter (`scene/volumetric/*`), so routes, the timeline, OSC and MIDI reach
// it. Quality (grid, slices, shadow taps, subsamples) is the tier's, never the scene's (ADR-2213).

#include <glm/geometric.hpp>
#include <glm/glm.hpp>
#include <glm/vec3.hpp>

#include <algorithm>
#include <cstdint>

namespace avgen::scene {

// A local volume (volumetrics B3): where the environment's air exists. `None` is the unbounded layer it always was.
// A box or an ellipsoid keeps the air inside it, with a soft edge, so a stage's haze can be a pocket instead of a
// layer that is unbounded below. The air's own profile (height layer, noise, horizon growth) still shapes the density
// inside; the region only multiplies it by 0..1.
enum class VolumetricRegionShape : std::uint8_t { None = 0, Box = 1, Ellipsoid = 2 };

struct VolumetricRegion {
    VolumetricRegionShape shape = VolumetricRegionShape::None;
    glm::vec3 center{0.0f};
    // Half the box's size per axis, or the ellipsoid's semi-axes, in metres.
    glm::vec3 halfExtent{10.0f, 5.0f, 10.0f};
    // Metres over which the air fades to nothing, measured inward from the boundary; 0 is a hard edge.
    float edge = 2.0f;

    [[nodiscard]] bool operator==(const VolumetricRegion&) const = default;
};

struct VolumetricLight {
    bool enabled = false;
    // View distance in metres the froxel grid reaches; the surface fog carries the air beyond it.
    float distance = 200.0f;
    // A multiplier on the light the air scatters toward the eye (not on its density or extinction).
    float intensity = 1.0f;
    // ADR-2580: bounds the environment's air to a region (default: the unbounded layer).
    VolumetricRegion region;
    // ADR-2581: the air in front of a cloud is lit, the air behind it is not drawn over it (default off).
    bool cloudDepth = false;

    [[nodiscard]] bool operator==(const VolumetricLight&) const = default;
};

inline constexpr float kVolumetricLightMinDistance = 1.0f;
inline constexpr float kVolumetricLightMaxDistance = 20000.0f;
inline constexpr float kVolumetricRegionMinHalfExtent = 0.01f;

// How much of the environment's air a point keeps: 1 inside the region, 0 outside, fading over `edge` metres inward.
// Pure; the froxel inject's WGSL twin is `vlRegionWeight` (shaders/volumetric_light.wgsl). 1 when there is no region.
[[nodiscard]] inline float volumetricRegionWeight(const VolumetricRegion& region, const glm::vec3& p) {
    if (region.shape == VolumetricRegionShape::None) {
        return 1.0f;
    }
    const glm::vec3 h = glm::max(region.halfExtent, glm::vec3(kVolumetricRegionMinHalfExtent));
    const glm::vec3 d = p - region.center;
    float sd = 0.0f; // signed distance to the boundary: negative inside
    if (region.shape == VolumetricRegionShape::Box) {
        const glm::vec3 q = glm::abs(d) - h;
        sd = std::max(q.x, std::max(q.y, q.z));
    } else {
        sd = (glm::length(d / h) - 1.0f) * std::min(h.x, std::min(h.y, h.z));
    }
    if (sd > 0.0f) {
        return 0.0f;
    }
    if (region.edge <= 0.0f) {
        return 1.0f;
    }
    const float t = std::clamp(-sd / region.edge, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

} // namespace avgen::scene
