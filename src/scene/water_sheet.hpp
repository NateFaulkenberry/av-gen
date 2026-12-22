#pragma once

// A flat sheet of water with an outline (ADR-3171): the mesh a gltf node's `waterMaterials` draws as the engine's
// water. An agent that wants "a pond here" or "a stream through there" gives an outline, an ellipse or a centreline;
// this turns it into one ring of points in the xz plane (each with its own height), triangulates it, and writes a
// small GLB whose one material is called `kWaterSheetMaterial`. Pure geometry, no engine state, so a test can hold
// each step.

#include "core/error.hpp"

#include <glm/glm.hpp>

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace avgen::scene {

// The glTF material name the sheet carries, and so the key of the node's `waterMaterials`.
inline constexpr const char* kWaterSheetMaterial = "Water";

inline constexpr std::size_t kMaxWaterRingPoints = 512; // a ring of more points is refused
inline constexpr float kMaxWaterExtent = 20000.0f;      // metres: the longest side of the ring's bounds

// An ellipse centred at `center` (x, z) with full widths `size` (x, z), at height `level`, `segments` points round
// (8..256). Counter-clockwise seen from above.
[[nodiscard]] Result<std::vector<glm::vec3>> waterEllipseRing(glm::vec2 center, glm::vec2 size, float level,
                                                              std::uint32_t segments);

// The outline of a channel: a centreline of points (x, y, z) with a width in metres. The line is smoothed through its
// points (a Catmull-Rom curve, so a handful of waypoints bends like a stream) and offset half the width to each side;
// the height at each point is the point's own y. At least two points. The ring runs down the left bank and back up
// the right. A bend tighter than the width, which would fold the bank over itself, is refused.
[[nodiscard]] Result<std::vector<glm::vec3>> waterChannelRing(std::span<const glm::vec3> centreline, float width);

// A ring is usable when it has 3..kMaxWaterRingPoints finite points, a non-trivial area, an extent under
// kMaxWaterExtent and no two edges crossing. `what` names the shape in the message.
[[nodiscard]] Result<void> checkWaterRing(std::span<const glm::vec3> ring, const std::string& what);

// Twice the signed area of the ring in the xz plane, positive when it runs counter-clockwise seen from above (+Y).
[[nodiscard]] float waterRingArea2(std::span<const glm::vec3> ring);

// Triangles (index triples) filling a checked ring, wound to face +Y. The ring may be either way round.
[[nodiscard]] Result<std::vector<std::uint32_t>> triangulateWaterRing(std::span<const glm::vec3> ring);

// The sheet as a GLB: one node, one mesh of the ring's points (its own y kept, relative to `origin`), normals +Y,
// one material named kWaterSheetMaterial. `origin` is the node's position in the world.
[[nodiscard]] Result<std::vector<std::uint8_t>> buildWaterSheetGlb(std::span<const glm::vec3> ring, glm::vec3 origin);

} // namespace avgen::scene
