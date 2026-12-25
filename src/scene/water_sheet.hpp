#pragma once

// A flat sheet of water with an outline (ADR-3171): the mesh a gltf node's `waterMaterials` draws as the engine's
// water. An agent that wants "a pond here" or "a stream through there" gives an outline, an ellipse or a centreline;
// this turns it into one ring of points in the xz plane (each with its own height), triangulates it, and writes a
// small GLB whose one material is called `kWaterSheetMaterial`. Pure geometry, no engine state, so a test can hold
// each step.

#include "core/error.hpp"
#include "scene/scene_types.hpp"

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

// ---- flowing channels (ADR-3182) -------------------------------------------------------------------------------
//
// A channel made from a centreline is not just an outline: it is a strip of lanes that carries the water's flow on
// every vertex, the way the terrain's own river does (ADR-099). The vertex normal's xz is the downstream direction and
// its y is the speed there as a multiple of the surface's `flow` (the ordinary midstream speed, metres per second), so
// the shader advects its ripples and foam along the path. Speed follows the bed: faster where the path is steeper or
// the channel narrower (Manning and continuity), slowest at the banks (a parabola across), and still fast for a few
// widths below a steep step, which is the churn at the foot of a falls.

// How many times the ordinary speed a lane may carry: a falls runs up to this.
inline constexpr float kWaterLaneHeadroom = 4.0f;
// Lanes across the channel, bank to bank (bank, mid, centre, mid, bank).
inline constexpr std::size_t kWaterChannelLanes = 5;

// One point of a channel's centreline: where (x, y, z) and how wide the channel is there (metres).
struct WaterChannelPoint {
    glm::vec3 position{0.0f};
    float width = 1.0f;
};

// One sample down the smoothed centreline.
struct WaterChannelSample {
    glm::vec3 position{0.0f};
    glm::vec2 direction{1.0f, 0.0f}; // downstream, unit, in xz
    float width = 1.0f;
    float along = 0.0f;              // metres from the first point
    float slope = 0.0f;              // downhill drop per metre of run (0 where flat or rising)
    float speed = 1.0f;              // midstream speed as a multiple of the ordinary speed (0.3..kWaterLaneHeadroom)
};

// The flowing sheet: vertices with the flow lane in the normal and (bed depth guess, 1 at the centreline .. 0 at the
// bank) in the uv, triangles facing +Y, and the outline ring (left bank down, right bank back up) for the checks.
struct WaterChannelMesh {
    std::vector<WaterChannelSample> samples;
    std::vector<glm::vec3> positions;
    std::vector<glm::vec3> normals;
    std::vector<glm::vec2> uvs;
    std::vector<std::uint32_t> indices;
    std::vector<glm::vec3> ring;
    float fastest = 1.0f;            // the largest midstream speed multiple along the channel
    bool runsUphill = false;         // the last point is higher than the first
};

// How much of the midstream speed a lane keeps at `r` (-1 one bank, 0 the centre, +1 the other bank).
[[nodiscard]] float waterChannelShear(float r);

// The channel strip for a centreline of at least two points. Smoothed through the points in xz (Catmull-Rom); the
// height between points never overshoots them (monotone), so a step down stays a step and never rises before it.
// Refused like waterChannelRing: too few points, a non-positive width, two points at one place, a bend tighter than
// the width.
[[nodiscard]] Result<WaterChannelMesh> buildWaterChannel(std::span<const WaterChannelPoint> centreline);

// A GLB of any water mesh: positions relative to `origin`, the given normals (the flow lanes; not normalised) and uvs,
// one material named kWaterSheetMaterial.
[[nodiscard]] Result<std::vector<std::uint8_t>> buildWaterMeshGlb(std::span<const glm::vec3> positions,
                                                                  std::span<const glm::vec3> normals,
                                                                  std::span<const glm::vec2> uvs,
                                                                  std::span<const std::uint32_t> indices,
                                                                  glm::vec3 origin);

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

// Gives a modelled sheet the lanes a current needs (ADR-3199). An imported model's normals are its surface's: they
// already lean downhill, but their height is a slope and not a speed, so a curtain read as standing still. Every vertex
// is set to run at the sheet's own speed, downhill where it slopes. A sheet that carries lanes already (their normals
// are longer than 1) or that is level throughout is left alone. Returns whether anything changed.
bool laneModelledSheet(MeshData& mesh);

} // namespace avgen::scene
