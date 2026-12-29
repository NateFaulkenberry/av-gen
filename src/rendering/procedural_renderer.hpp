#pragma once

// GPU side of procedural geometry (ADR-023/025/029): per object a source mesh (uploaded when
// its hash changes), an instance storage buffer (uploaded when structureVersion changes), a
// 256-byte object uniform slot (material, object matrix) and a deformer uniform block (per
// frame); one DrawIndexed(indexCount, instanceCount) per visible object inside the scene's lit
// pass, with the same frame/material/IBL bind groups as entities. Shader: shaders/procedural.wgsl.
//
// Fields: objects with at least one usable effector get an effector compute pass
// (shaders/points.wgsl) that turns the base record buffer into a "live" buffer the draw reads;
// Field deformers, the emissive field and Point sources are resolved into the per-object
// uniforms. The FieldBlock uniform (rendering/field_uniforms.hpp) is bound to both the draw
// (group 1 binding 3) and the effector pass (group 0 binding 3).
//
// Culling and LOD (ADR-029): an object with scene::LodSettings::cull or lodCount > 1 gets a second
// compute pass (shaders/cull.wgsl) after the effector pass. It classifies every record against the
// frustum/distance/screen-size limits, picks a LOD level and compacts the survivors per level with
// the same stable prefix-sum scan the particles use; the draw is then one drawIndexedIndirect per
// level, reading its instance through the level's visible list (group 1 binding 5) and using that
// level's mesh. Every object's indirect args live in one shared buffer, kMaxLodLevels slots each,
// addressed by the object's stats slot (ADR-051): a draw against one of eleven separate buffers
// measured about a tenth of a millisecond more per buffer than the same draw against a shared one. Objects with the defaults (cull off, lodCount 1) keep the direct draw and every
// buffer byte-identical.
//
// Splines (ADR-026): the SplineBuffers storage buffer (rendering/spline_buffers.hpp) is bound to
// the draw at group 1 binding 4; Path deformers are resolved to a spline slot and a final
// pathScale (units of arc length per object unit; "fit" divides the length by the source
// extent along the deformer axis) in the per-object deformer block.

#include "core/error.hpp"
#include "core/time.hpp"
#include "rendering/draft.hpp"
#include "rendering/render_stats.hpp"
// The culling decision -- FrustumPlanes, CullCamera, frustumPlanes, cullProjScale, cullLodLevel,
// InstanceBounds, instanceBounds, objectFullyCulled -- and the reason codes that name it. Device-
// free, and included here so every caller keeps reaching the decision through this header.
#include "rendering/visibility.hpp"
#include "scene/procedural.hpp"
#include "scene/scene.hpp"
#include "core/plant_chain.hpp"
#include "spatial/effector.hpp"

#include <webgpu/webgpu_cpp.h>

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace avgen::gpu {
class Context;
class FrameTimeline;
class ShaderLibrary;
} // namespace avgen::gpu

namespace avgen::rendering {

class FieldUniforms;
class SplineBuffers;

struct ProceduralStats {
    std::uint32_t objects = 0;          // visible procedural objects drawn this frame
    std::uint32_t sourceMeshes = 0;     // cached source meshes
    std::uint32_t sourceVertices = 0;   // sum over drawn objects
    std::uint32_t sourceTriangles = 0;
    std::uint64_t instances = 0;        // sum over drawn objects
    // sourceTriangles * instances: the geometry these objects CONTAIN, counted before LOD picks a
    // level and before the cull pass rejects anything. It is not what any pass drew -- for that,
    // read the `submitted*` counters below, which are accumulated as the draws are recorded.
    std::uint64_t logicalTriangles = 0;
    std::uint64_t instanceBufferBytes = 0;
    std::uint32_t deformers = 0;        // enabled deformers over drawn objects
    std::uint32_t windObjects = 0;      // ADR-055: drawn objects whose vertex stage sways this frame
    // ADR-056 Tier 1. `simActive` is how many specimens hold a simulation slot, `simAwake` how many
    // were actually integrated (the rest are asleep), `simExamined` how many records the level-of-
    // detail pass looked at -- the number that must not track the size of the population -- and
    // `simSlotWrites` how many separate slot-map uploads the churn cost.
    std::uint32_t simObjects = 0;
    std::uint32_t simActive = 0;
    std::uint32_t simAwake = 0;
    std::uint32_t simExamined = 0;
    std::uint32_t simSlotWrites = 0;
    double cpuUpdateMs = 0.0;           // rebuild + upload time this frame
    std::uint32_t uploads = 0;          // instance buffer uploads this frame
    std::uint32_t drawCalls = 0;        // draws issued: one per object, or one per populated LOD level
    std::uint32_t wireDraws = 0;        // ADR-1073: wire-line draws (also counted in drawCalls)
    // ADR-077: the geometry actually handed to each class of pass, accumulated while the draws are
    // recorded. A direct draw's instance count is the CPU's own; an indirect draw's was written by
    // the cull pass on the GPU, so it is taken from the last completed cull readback and counted in
    // `estimatedDraws` -- which is why these three and `logicalTriangles` must never be added up or
    // swapped for each other.
    SubmittedGeometry submittedCamera;
    SubmittedGeometry submittedDepth;
    SubmittedGeometry submittedShadow;
    // ADR-1600: casting objects some shadow view can reach this frame (the shadow list's own cull did not prove them
    // out), so the frame's caster count includes the procedural world and not only entities.
    std::uint32_t shadowCasterObjects = 0;
    // ADR-1603: visible objects whose material refracts (drawn in the refraction phase when it runs).
    std::uint32_t refractiveObjects = 0;
    std::uint32_t refractiveDraws = 0;
    std::uint32_t unlitFastDraws = 0;   // ADR-1673: lit-pass draws taken by the unlit fast path (fs_proc_unlit)
    std::uint32_t plainDraws = 0;       // ADR-2237: draws, every pass, given the plain-mesh vertex variant
    // Pipeline, bind-group and buffer binds this renderer recorded, over every pass. It tracks what
    // it has bound and skips the rest, so `redundantBindsAvoided` is what that tracking saved.
    StateChangeCounters state;
    // Submission accounting (the world optimisation spec's P1/P2). `indirectDraws` counts every
    // indirect draw actually recorded, over every pass -- the camera's, the depth prepass's and
    // each shadow cascade's -- because that is the number the frame pays for, not the number the
    // camera pass alone issues. `emptyIndirectDraws` is how many of those had no instances in the
    // last completed cull readback: the CPU cannot know a level is empty when it records the draw,
    // because the count is written by the GPU, so this is the measure of what that costs.
    std::uint32_t indirectDraws = 0;
    std::uint32_t emptyIndirectDraws = 0;
    std::uint32_t skippedIndirectDraws = 0; // levels not recorded because they have been empty
    // Objects whose whole record set is provably outside the frustum / distance / screen-size
    // limits this frame. Their cull dispatches and every one of their indirect draws, in every
    // pass, are skipped: the GPU would have written zero to each level's instance count.
    std::uint32_t culledObjects = 0;
    // ADR-2421: the Draft city, decided on the CPU. Objects it applied to this frame, those it proved out of the camera's
    // view (and so recorded in no pass but the shadows), and how many it drew at each simplified level.
    std::uint32_t draftCityObjects = 0;
    std::uint32_t draftCityCulled = 0;
    std::uint32_t draftCityLevels[3] = {0, 0, 0};
    // ADR-2510: of those, the objects the batch drew (in whichever passes ADR-2421 chose), and the draws it took to draw
    // them over every pass (members that share a mesh, a material and adjacent records share a draw).
    std::uint32_t draftCityBatched = 0;
    std::uint32_t draftCityBatchDraws = 0;
    // ADR-2515: of those, the objects shaded at the ReducedLights tier (the Draft city's lights).
    std::uint32_t draftCityReducedLights = 0;
    // Fields (ADR-025)
    std::uint32_t effectorObjects = 0;   // objects that ran the effector pass this frame
    std::uint64_t effectorInstances = 0; // records processed by the effector pass this frame
    std::uint32_t effectors = 0;         // usable effectors over those objects
    std::uint32_t effectorDispatches = 0; // effector compute passes encoded this frame
    std::uint32_t cullDispatches = 0;     // cull compute passes encoded this frame
    double effectorPassMs = -1.0;        // GPU time of the last measured effector pass (-1 = none / unavailable)
    std::uint32_t pointObjects = 0;      // objects drawn as Point billboards
    std::uint32_t fieldDeformers = 0;    // enabled Field deformers bound to a slot
    std::uint32_t pathDeformers = 0;     // enabled Path deformers bound to a spline slot (ADR-026)
    // Culling and LOD (ADR-029). Counts come from an asynchronous readback of the cull pass's
    // stats buffer, so they lag the drawn frame by a frame or two; they cover only the objects
    // whose cull pass ran (visibleInstances + culledInstances = those objects' instance total).
    std::uint32_t cullObjects = 0;        // objects whose cull pass was encoded this frame
    std::uint64_t culledInstances = 0;    // instances rejected by frustum / distance / screen size
    std::uint64_t visibleInstances = 0;   // instances that survived, over all LOD levels
    std::uint64_t lodCounts[4] = {0, 0, 0, 0}; // survivors per LOD level
    // ADR-287: the same accounting for the **shadow caster list**, which is a different set from
    // the camera's and must be reported as one. Before the second list existed these were the
    // camera's numbers by construction -- on Glowmere multicam, 496 visible and 496 casting was one
    // number printed twice -- so they are counted separately now precisely so nobody can read them
    // as one again.
    std::uint64_t shadowInstances = 0;         // instances drawn into the shadow maps, over all rungs
    std::uint64_t shadowLodCounts[4] = {0, 0, 0, 0};
    std::uint32_t shadowCullObjects = 0;       // objects that built a shadow caster list this frame
    double cullMs = -1.0;                 // GPU time of the last measured cull pass (-1 = none / unavailable)
    // ADR-1117: generator objects. `generatorCells` is the windows' total this frame (the records the
    // kernel wrote, present or not); `generatorBytes` the record buffers they own (capacity, not use).
    std::uint32_t generatorObjects = 0;
    std::uint64_t generatorCells = 0;
    std::uint64_t generatorBytes = 0;
    std::uint32_t generatorDispatches = 0;
    std::uint32_t fiberStrandObjects = 0; // ADR-1181: Fiber objects whose centre lines the strand pass wrote
    std::uint64_t fiberStrands = 0;       // records it integrated
    double generatorMs = -1.0;            // GPU time of the last measured generator pass
};

// The generator kernel's parameters (shaders/generator.wgsl `GeneratorParams`, 224 bytes, ADR-1117).
struct GeneratorUniforms {
    glm::mat4 genToObject;   // distributionTransform
    glm::vec4 rotation;      // its rotation (x, y, z, w)
    glm::vec4 scaleInfo;     // its scale xyz
    glm::ivec4 window;       // origin x, origin z, count x, count z
    glm::ivec4 region;       // min x, min z, max x, max z (inclusive cells)
    glm::uvec4 hashing;      // seed, presence (16-bit), cluster cells, contrast (16-bit)
    glm::uvec4 flags;        // x = bounded, y = disc
    glm::vec4 cell;          // cell size, jitter, size min, size max
    glm::vec4 shape;         // tilt, value random, emissive random, emissive sparsity
    glm::vec4 ground;        // height, amplitude, frequency, the ground seed (u32 bits)
    glm::vec4 disc;          // centre x, centre z, radius, 0
};
static_assert(sizeof(GeneratorUniforms) == 224);
// ADR-1950: the "tiles" kernel's own block (shaders/generator.wgsl TileParams), bound at 2 beside GeneratorParams. A
// "cells" generator binds one too, of zeros, which its kernel never reads.
struct GeneratorTileUniforms {
    glm::vec4 a;          // continent wavelength, land threshold, shore band, inland band
    glm::vec4 b;          // sea level, sea depth, shore rise, hill wavelength
    glm::vec4 c;          // hill height, octaves, hill warp, warp wavelength
    glm::vec4 d;          // hill low, hill high, crown threshold, crown flatten
    glm::vec4 e;          // region wavelength, region variation, path width, path lift
    glm::uvec4 info;      // seed, path points, children per side, hole valid
    glm::ivec4 hole;      // min x, min z, max x, max z (this ring's cells)
    glm::ivec4 morph;     // ADR-1995: block ratio (0 = off), samples per side at the morph pitch (0 = the tile's own),
                          // z: ADR-1953 children at the lowest, 0
    glm::vec4 water0;     // ADR-1965: river count, pond count, valley count, height scale
    glm::vec4 skirt;      // skirt depth (m), the source box's thickness (m), 0, 0
    glm::vec4 morphBand;  // ADR-1995: start, end (Chebyshev metres from the camera), camera x, z (generator space)
    glm::vec4 morph2;     // ADR-1995: the coarser ring's sample pitch (m), the contour fade (fraction of a step), 0, 0
    std::array<glm::vec4, 8> path;  // two points per lane
    // ADR-1965: the rivers, ponds and dry valleys (scene/tile_terrain.hpp), points pooled two per lane
    std::array<glm::vec4, scene::kMaxTileRivers> riverInfo;   // first point, point count, width, valley width
    std::array<glm::vec4, scene::kMaxTileRivers> riverLevel;  // source level, mouth level, length, lip (ADR-1999) (m)
    std::array<glm::vec4, scene::kMaxTileRivers> riverBounds; // min x, min z, max x, max z, widened by half the valley
    std::array<glm::vec4, scene::kMaxTileRiverPool / 2> riverPts;
    std::array<glm::vec4, scene::kMaxTilePonds> ponds;        // centre x, centre z, radius, basin width
    std::array<glm::vec4, scene::kMaxTilePonds> pondB;        // level, shore noise, lip, step (ADR-1999)
    std::array<glm::vec4, scene::kMaxTileValleys> valleyInfo; // first point, point count, valley width, depth
    std::array<glm::vec4, scene::kMaxTileValleys> valleyB;    // min x, min z, max x, max z (widened)
    std::array<glm::vec4, scene::kMaxTileValleys / 4> valleyFrac; // each valley's depth fraction, four per lane
    std::array<glm::vec4, scene::kMaxTileValleyPool / 2> valleyPts;
    // ADR-1992: the raised land
    glm::vec4 land0;                                          // ridge count, rise count, bank width (ADR-1999), 0
    std::array<glm::vec4, scene::kMaxTileRidges> ridgeInfo;   // first point, point count, width, height
    std::array<glm::vec4, scene::kMaxTileRidges> ridgeB;      // min x, min z, max x, max z (widened)
    std::array<glm::vec4, scene::kMaxTileRidgePool / 2> ridgePts;
    std::array<glm::vec4, scene::kMaxTileRises> rises;        // centre x, centre z, radius, edge
    std::array<glm::vec4, scene::kMaxTileRises / 4> riseH;    // heights, four per lane
    std::array<glm::vec4, scene::kMaxTileRidges / 4> ridgeNoise; // ADR-1994
    std::array<glm::vec4, scene::kMaxTileRises / 4> riseNoise;
    glm::vec4 riverStep;  // ADR-1999: each river's water step below its bank (m), one per lane
    // ADR-1953: the moving ground (scene/tile_dynamics.hpp), the same for every tiles generator in the frame.
    glm::vec4 dyn;        // t (s), amplitude, wave count, event count
    glm::vec4 breath;     // amplitude, period, wavelength, 1 when anything moves
    glm::vec4 roll;       // rolling x, z (m/s), 0, 0
    glm::vec4 ring0;      // amplitude, speed, wavelength, width
    glm::vec4 ring1;      // decay, crest, contour interval (0 = none, ADR-1970), contour offset
    glm::vec4 waterMotion;  // ADR-1965: river waves, pond waves, river drift amplitude, drift wavelength
    glm::vec4 waterMotion2; // drift speed, 0, 0, 0
    std::array<glm::vec4, 12> waves;  // per wave: (circular, amplitude, wavelength, speed),
                                      // (cos heading | centre x, sin heading | centre z, sharpness, crest),
                                      // (onLand, onWater, phase, 0)
    std::array<glm::vec4, 16> events; // x, z, time, strength (the frame's visible events, newest first)
    // ADR-1954: the landing springs.
    glm::vec4 spring0;    // depth, frequency (Hz), damping, ripple speed
    glm::vec4 spring1;    // ripple radius, spring count, ADR-1960 glow radius, 0
    std::array<glm::vec4, scene::kMaxTileSprings> springs; // x, z, time, strength (CP-D r2: 256)
};
// ADR-1965: 79 lanes more than before; ADR-1992: valleys +4 info +4 bounds +1 frac +16 points, raised land +59
static_assert(sizeof(GeneratorTileUniforms) == (140 + 25 + 59 + 4 + 2 + 1) * 16 + scene::kMaxTileSprings * 16); // ADR-1995: +2; ADR-1999: +1
// Packs a "tiles" generator's block for a camera at `cameraGen` (generator space), the live reach applied, and (ADR-1953)
// the scene's moving ground at time `t`.
[[nodiscard]] GeneratorTileUniforms packGeneratorTiles(const scene::ProceduralGeometry& object, const glm::vec3& cameraGen,
                                                       float reach, const scene::TileDynamics& dyn = {},
                                                       float t = 0.0f);
// Packs one generator object's kernel parameters for `window` (scene/generator.hpp).
[[nodiscard]] GeneratorUniforms packGenerator(const scene::ProceduralGeometry& object, const scene::GeneratorWindow& window);
// The camera in a generator object's own lattice space: inverse(objectMatrix * distributionTransform).
[[nodiscard]] glm::vec3 generatorCameraSpace(const scene::ProceduralGeometry& object, const glm::mat4& objectMatrix,
                                             const glm::vec3& cameraWorld);

// Per-object result of the cull pass (blocking readback; tests and tools).
struct CullCounts {
    std::uint32_t records = 0;  // instances the pass looked at
    std::uint32_t visible = 0;  // sum of `lod`
    std::uint32_t culled = 0;   // records - visible
    std::array<std::uint32_t, 4> lod{};
    // ADR-287's second list, read from its own slot in the same stats buffer. Zero for an object
    // that does not cast, and for every object in a frame with no shadow views.
    std::uint32_t shadowVisible = 0;
    std::array<std::uint32_t, 4> shadowLod{};
};

// The deformer record as the shader sees it (64 bytes, std140-compatible). Mirrors
// shaders/procedural.wgsl `DeformerUniform`.
struct DeformerUniform {
    glm::vec4 axisKind;      // xyz = unit axis, w = kind code: DeformerKind (0..8) + 16 for world space, -1 = disabled slot
    glm::vec4 centerAmount;  // xyz = center, w = amount
    glm::vec4 params;        // x = frequency (sine) | spatial scale (noise, displacement) | field slot (field) | spline slot (path), y = speed | alongNormal (field) | resolved pathScale (path), z = phase | pathOffset (path), w = falloff | pathRoll (path)
    glm::vec4 extra;         // xyz = displacementAxis (sine, bend direction) | axisMask (noise); w = seed as float bits
};
static_assert(sizeof(DeformerUniform) == 64);

// Group 1 binding 2 (one buffer per object, written every frame). The object/parent matrix and
// the material live in the 256-byte ObjectUniforms slot at group 1 binding 0 (same layout as
// entities), so this block stays small and std140-trivial.
struct ProceduralUniforms {
    glm::vec4 timeInfo;      // x = render time, y = deformer count, z = epsilon for normals, w = 1 when a depth-only
                             // draw runs the material program for its cutout (ADR-1590)
    glm::vec4 fieldInfo;     // x = emissive field slot (-1 none), y = emissive field amount, z = point source (1/0), w = 0
    // x = last frame's render time (ADR-035 velocity: deformation motion).
    // y = the Tier 1 wind lookup gate (simActive), uniform across the draw.
    // z = ADR-155: this rung's material tier. The scatter path issues one indirect draw per
    //     (layer, rung) and each rung already has its own uniform slot, so a tier written here is
    //     per-rung assignment with no new plumbing -- and rung tracks projected size, so the
    //     foreground stays at the finest rung and is never demoted. That is the distinction the
    //     frame-global arm could not make, and the reason it failed §50 while saving 5.64 ms.
    // w = 0.
    glm::vec4 prevInfo;
    // ADR-055 Tier 0 vegetation motion: the species response, resolved on the CPU by
    // wind::motionResponse so the vertex stage evaluates no physics at all. windSway.w gates the
    // whole path, and is uniform across a draw, so a boulder pays nothing.
    glm::vec4 windSway;      // x = steady gain, y = gust gain, z = flutter gain, w = 1 when it sways
    glm::vec4 windTiming;    // x = sway delay (s), y = flutter omega (rad/s), z = bend curve exponent,
                             // w = bend limit (fraction of the plant's height)
    glm::vec4 windPlant;     // x = base y (post-source object space), y = 1 / extent y, z = extent y,
                             // w = per-instance amplitude variance
    // ADR-057: the living chromatic field. x = hue swing in turns (0 disables the whole path and
    // is uniform across a draw, so a rock pays nothing), y = 1/metres, z = radians per second.
    // ADR-904: w = 1 when the draw's program writes emission and leaves the instance's variation to
    // the engine, which then reads that variation as a hue rotation and a gain (0 everywhere else).
    glm::vec4 chroma;
    // Step 1 of the transform chain (procedural.hpp): the source mesh's own placement, applied
    // before the deformer stack so it matches ProceduralGeometry::instanceMatrix() on the CPU.
    // It lives in the uniform rather than baked into the mesh because source/position|rotation|scale
    // are live parameters.
    glm::mat4 sourceMatrix;
    glm::mat4 sourceNormalMatrix; // inverse transpose of sourceMatrix
    DeformerUniform deformers[scene::kMaxDeformers];
    // ADR-1073: the wire lines (vs_proc_wire / fs_proc_wire only): rgb = colour x intensity, w = opacity.
    // The width rides in prevInfo.w. It fills the 768-byte slot the 752-byte block was padded to.
    glm::vec4 wire{0.0f};
};
static_assert(sizeof(ProceduralUniforms) == 48 + 64 + 128 + 64 * scene::kMaxDeformers + 16);

// The effector pass parameters (shaders/points.wgsl `PointsParams`, 528 bytes).
struct EffectorPassUniforms {
    glm::mat4 objectToWorld;
    glm::mat4 worldToObjectRotation; // transpose of the rotation-only part of objectToWorld
    glm::uvec4 info;                 // x = record count, y = effector count
    spatial::EffectorGpu effectors[spatial::kMaxEffectors];
};
static_assert(sizeof(EffectorPassUniforms) == 128 + 16 + 48 * spatial::kMaxEffectors);

// The cull pass parameters (shaders/cull.wgsl `CullParams`, 256 bytes).
inline constexpr std::uint32_t kMaxCullDepthLayers = 6; // shaders/cull.wgsl CullParams

// ADR-108: how many *extra* material parts one cull decision may serve. A multi-material asset is
// one spatial instance set drawn several times, so its parts are culled once and each part's
// indirect args are written from that one decision. Each entry costs 32 bytes of the cull uniform;
// an asset with more parts than this culls the extras on their own, which is what every part did
// before this existed.
inline constexpr std::uint32_t kMaxCullFanout = 7;

// How many shadow views the cull pass may test a caster against (shaders/cull.wgsl
// kMaxShadowCullViews). The same eight `rendering::kMaxShadowViews` allows, asserted against it in
// the .cpp so the two cannot drift; a frame never has more, because the atlas has eight layers.
inline constexpr std::uint32_t kMaxShadowCullViews = 8;

// One material part served by another object's cull (shaders/cull.wgsl `CullFanout`).
struct CullFanout {
    glm::uvec4 indexCounts; // index count of each LOD level of THIS part's mesh
    glm::uvec4 slot;        // x = the part's camera indirect-args / stats slot, y = its shadow slot
};
static_assert(sizeof(CullFanout) == 32);

struct CullPassUniforms {
    glm::mat4 objectToWorld;
    glm::vec4 planes[6];      // frustum planes (left, right, bottom, top, near, far)
    glm::vec4 cameraPos;      // xyz = camera position, w = projScale
    glm::vec4 limits;         // x = maxDistance, y = minScreenRadius, z = source radius, w = object scale
    glm::vec4 thresholds;     // xyz = lodDistances, w = 0
    glm::uvec4 counts;        // x = record count, y = lod count, z = visible stride, w = scan blocks
    glm::uvec4 flags;         // x = cull enabled, y = thresholds are screen radii, z = stats slot, w = 0
    glm::uvec4 indexCounts;   // index count of each level's mesh
    // ADR-082. x = per-instance threshold spread, y = hysteresis dead zone, both as fractions of
    // the threshold. Kept apart because they differ in kind: the spread is a pure function of the
    // instance index and so is deterministic, while hysteresis reads the previous frame.
    glm::vec4 stability;
    // ADR-038 depth layers, as (start, end, density, detail). `flags.w` holds the count, so a
    // scene with no layers classifies exactly as it did before they existed.
    glm::vec4 depthLayers[kMaxCullDepthLayers];
    // ADR-108. x = how many entries of `fanout` are live; zero means this object's cull serves
    // only itself, which is the state every object was in before material parts shared one.
    glm::uvec4 fanoutInfo;
    CullFanout fanout[kMaxCullFanout];
    // ADR-287's second list. x = 1 when this dispatch builds the shadow caster list beside the
    // camera's, y = the indirect-args / stats slot that list's levels are written to.
    glm::uvec4 shadowInfo;
};
static_assert(sizeof(CullPassUniforms) == 304 + 16 * kMaxCullDepthLayers + 32 * kMaxCullFanout);

// The frame's shadow views as world-space plane sets, shared by every object's cull
// (shaders/cull.wgsl `ShadowVolumes`). Frame-global because the volumes are a property of the frame
// and not of the object -- one 784-byte buffer written once per frame, rather than 768 bytes
// appended to every object's own uniform.
struct ShadowVolumeUniforms {
    glm::uvec4 info;   // x = live view count (0 = no shadow maps this frame)
    glm::vec4 planes[kMaxShadowCullViews * 6];
};
static_assert(sizeof(ShadowVolumeUniforms) == 16 + 16 * kMaxShadowCullViews * 6);

class ProceduralRenderer {
public:
    ProceduralRenderer(gpu::Context& context, gpu::ShaderLibrary& shaders);
    ~ProceduralRenderer();
    ProceduralRenderer(const ProceduralRenderer&) = delete;
    ProceduralRenderer& operator=(const ProceduralRenderer&) = delete;

    // Creates pipelines for the given colour/depth formats and the frame/material/IBL bind group
    // layouts shared with the entity pipelines (group 0 frame, group 2 material, group 3 IBL);
    // group 1 is this renderer's own (object uniforms + instances + deformers + field block +
    // spline tables). `fieldBlock` is the FieldUniforms buffer and `splineTable` the
    // SplineBuffers buffer (zeroed private ones are created when null).
    [[nodiscard]] Result<void> init(wgpu::TextureFormat colorFormat, wgpu::TextureFormat depthFormat,
                                    const wgpu::BindGroupLayout& frameLayout,
                                    const wgpu::BindGroupLayout& materialLayout,
                                    const wgpu::BindGroupLayout& iblLayout, std::uint32_t sampleCount = 1,
                                    wgpu::Buffer fieldBlock = nullptr, wgpu::Buffer splineTable = nullptr,
                                    wgpu::Buffer gridTable = nullptr);
    [[nodiscard]] Result<void> reload(); // hot reload of procedural.wgsl / points.wgsl / cull.wgsl (keeps buffers)

    // ADR-1493: the lit pass draws through a pipeline variant whose material programs are compiled to straight-line
    // WGSL (scene/material_compiler.hpp). Off by default; the live editor and the live profile turn it on. A
    // variant is built on Dawn's workers when the programs' structure changes, and until it is ready (or if it fails)
    // the interpreter's pipelines draw, so a change never stalls a frame.
    void setCompiledMaterials(bool on);
    void setCompiledMaterialsSuppressed(bool suppressed); // ADR-1812: the `interpreted` diagnostic arm
    // Per frame, after the material program block is packed: the programs the next draws will read.
    void noteMaterialPrograms(std::span<const scene::MaterialProgramGpu> programs);
    // A variant still compiling (0 or 1), and whether this frame's lit draws use one.
    [[nodiscard]] std::size_t pendingCompiles() const;
    [[nodiscard]] bool compiledMaterialsActive() const;

    // Per frame, before the lit pass: uploads source meshes (cached by `meshHash`) and instance
    // buffers that changed, writes the deformer/time and object uniforms, and encodes the
    // effector compute pass for objects with effectors. The scene is const here, so the engine
    // side must call `ProceduralGeometry::rebuild()` before rendering; `structureVersion` and
    // `meshHash` are the change signals this renderer keys uploads on (an object with an empty
    // `instances` or a zero `meshHash` is skipped). Per-object GPU state is keyed by the object's
    // name. `objectMatrices[i]` is the parent matrix for scene.procedurals[i] (identity when the
    // scene places them itself; missing entries = identity). `fields` resolves field names to
    // slots (null = no fields: effectors, Field deformers and emissive fields are inert);
    // `splines` resolves Path deformer spline names to slots (null = Path deformers are inert).
    void update(wgpu::CommandEncoder& encoder, const scene::Scene& scene,
                const std::vector<glm::mat4>& objectMatrices, const FrameTime& time,
                const FieldUniforms* fields = nullptr, const SplineBuffers* splines = nullptr);
    // Inside the lit pass (frame and IBL bind groups already set by the caller): sets its own
    // pipeline and group 1, the material group via `materialBindGroup`, and draws every visible
    // object. Opaque objects only in this phase (blend materials are drawn opaque).
    void draw(wgpu::RenderPassEncoder& pass, const scene::Scene& scene,
              const std::function<wgpu::BindGroup(const scene::Material&)>& materialBindGroup);
    // The same draws with the depth-only pipeline, for the depth prepass and the shadow passes
    // (ADR-034): the same vertex stage and the same instance buffer, so instanced procedural
    // geometry casts shadows without a second data path.
    // The shadow passes: like drawDepthOnly, but objects that do not cast are left out.
    void drawShadow(wgpu::RenderPassEncoder& pass, const scene::Scene& scene,
                    const std::function<wgpu::BindGroup(const scene::Material&)>& materialBindGroup);
    void drawDepthOnly(wgpu::RenderPassEncoder& pass, const scene::Scene& scene,
                       const std::function<wgpu::BindGroup(const scene::Material&)>& materialBindGroup);
    // ADR-1603: the refraction phase. While `setRefractionPhase(true)`, `draw` and `drawDepthOnly` leave out every
    // object whose material refracts (shadows still cast), and `drawRefractive` -- after the refraction copy, with the
    // frame group that binds it -- draws them with `fs_proc_refract`. Off (the default, and the ladder's Low and
    // Emergency), a refractive object draws in the lit pass as its opaque material. `hasRefractive()`: whether any
    // object updated this frame refracts and is visible.
    void setRefractionPhase(bool on) { refractionPhase_ = on; }
    // ADR-1673: the unlit fast path (on by default). Off draws every unlit surface through the full fs_proc, as before.
    void setUnlitFastPath(bool on);
    // ADR-2237: the plain-mesh vertex variant for draws with no enabled deformer (on by default). Off draws every
    // procedural through the general vertex program, as before.
    void setPlainVertexPath(bool on);
    // ADR-1805: live editor only. The pipelines built on first need (the unlit fast path, refraction) compile in the
    // background instead of on the frame that first needs them, which on a cold shader cache held the main thread for
    // 14-17 s when a set switched scenes. Until they land the surfaces draw their fallback: the full lit path (the
    // same colour within a level) and opaque (the ladder's Low look). Off -- the default, every offline render and
    // test -- they are created where first needed, as before.
    // How many of the on-demand pipelines (unlit fast path, refraction) a deferred frame started are still compiling.
    [[nodiscard]] std::size_t pendingPipelines() const;
    // Starts the ones any of the scene's procedurals could need, in view or not (SceneRenderer's of the same name).
    void prepareOnDemandPipelines(const scene::Scene& scene);
    // Keeps the finished ones alive on the device after this renderer (gpu::retainPipeline).
    void retainOnDemandPipelines();
    void setDeferredPipelines(bool on);
    // ADR-1603/1805: whether the refraction pipelines exist; creates them (or, deferred, starts or polls them).
    [[nodiscard]] bool refractionReady();
    [[nodiscard]] bool refractionPhase() const { return refractionPhase_; }
    // ADR-1640: whether a material's dispersion reaches the shader (QualitySettings::refractionDispersion). Read by
    // `update` when it packs the object slots, so set it before. Off, a dispersive material packs dispersion 0 and
    // draws the single read.
    void setRefractionDispersion(bool on) { refractionDispersion_ = on; }
    [[nodiscard]] bool hasRefractive() const;
    void drawRefractive(wgpu::RenderPassEncoder& pass, const scene::Scene& scene,
                        const std::function<wgpu::BindGroup(const scene::Material&)>& materialBindGroup);
    // ADR-1073: every object whose material asks for wire lines, its edge list drawn instanced over the
    // frame (blended, depth-tested unless `wire/occlude` is off, no depth write). Call inside the scene
    // pass after the opaque geometry and the sky.
    void drawWire(wgpu::RenderPassEncoder& pass, const scene::Scene& scene,
                  const std::function<wgpu::BindGroup(const scene::Material&)>& materialBindGroup);
    // Pumps the effector-pass timer after the frame's command buffer was submitted (update()
    // also does this at the start of the next frame).
    // The shared frame timeline (gpu/frame_timeline.hpp) this renderer's passes mark themselves
    // on. Null leaves them untimed.
    // ADR-146 / §5.9: when false, the GPU cull ladder's dead zone is forced to zero whatever the
    // scene authored, so an offline frame does not depend on the camera's history. Set from
    // `QualitySettings::lodHysteresisAllowed`; the ladder otherwise reads the authored value.
    // ADR-155: the first LOD rung that shades flat, or < 0 for none. Set from
    // `QualitySettings::flatTierFromRung`.
    void setFlatTierFromRung(int rung);
    // The flat tier's enum value, mirrored so this header need not include render_quality.hpp.
    // A static_assert in the .cpp pins it to `MaterialTier::Flat`.
    static constexpr int MaterialTierFlatValue = 2;
    void setLodHysteresisAllowed(bool allowed);
    // ADR-1094: the live LOD bias and draw-distance scale (QualitySettings::lodBias / drawDistanceScale), applied to each
    // object's authored LodSettings weighted by its importance (a hero's are left as authored). 1, 1 = as authored.
    void setLiveLevers(float lodBias, float drawDistanceScale);
    // ADR-2421: the Draft city. Reduced (true): a mesh object with no authored culling or LOD, no deformer, effector or
    // wind, draws its simplified level chosen from the distance, and not at all where the camera (or, for the shadow
    // passes, every shadow view) provably cannot reach it. False is the renderer exactly as it was.
    // Set from `QualitySettings::cityDraft`, which only Draft and the live ladder's lowest rungs raise.
    static constexpr DraftDeclaration draftDeclaration() {
        return {"city", "City", DraftTreatment::Reduced, "",
                static_cast<std::uint8_t>(draftBit(DraftTreatment::Full) | draftBit(DraftTreatment::Reduced))};
    }
    void setDraftCity(bool on) { draftCity_ = on; }
    void setPlantsLean(bool on) { plantsLean_ = on; } // ADR-3235, QualitySettings::plantsLean
    // ADR-2510: the Draft city's batch (on by default; `AVGEN_DRAFT_CITY_BATCH_OFF` turns it off for A/B timing). Off,
    // the Draft city draws as ADR-2421 left it. Only ever acts while the Draft city is on.
    void setDraftCityBatch(bool on) { draftCityBatch_ = on; }
    // ADR-2515: the Draft city's objects shade at the ReducedLights tier (at least; a rung ADR-155 demotes stays Flat).
    // Set by SceneRenderer with the froxel lists' rank order, so the tier's local-light budget keeps the brightest.
    // Only ever acts while the Draft city is on.
    void setDraftCityLights(bool on) { draftCityLights_ = on; }
    void setTimeline(gpu::FrameTimeline* timeline);
    void collectTimings();

    // The viewport the cull pass reasons about: the aspect of the frustum planes and the pixel
    // scale of `minScreenRadius` / screen-size LOD. Call it once per frame before update() with
    // the render target size; the default is 1920x1080. Ignored entirely when no object has
    // culling or LOD enabled.
    void setViewport(std::uint32_t width, std::uint32_t height);

    // The frame's shadow views, as world-space plane sets, for the shadow caster list (ADR-265 found it, ADR-287 built it).
    // Call once per frame before update(), with the same planes the depth passes are fitted from --
    // `SceneRenderer` hands over the set it built for the entity second cull, so the two caster
    // rules are asking about the same volumes rather than about two fits of them (§37).
    //
    // An empty span is how a frame says it has no shadow maps: every object's shadow list comes
    // back empty, its shadow indirect draws are not recorded, and the frame is exactly the one this
    // renderer produced before the second list existed.
    void setShadowViews(std::span<const FrustumPlanes> views);

    [[nodiscard]] const ProceduralStats& stats() const { return stats_; }
    // ADR-3274: put back what the counters were before a pass's draws were encoded again for another band of it.
    void restoreStats(const ProceduralStats& stats) { stats_ = stats; }
    // Drops cached meshes not used for `frames` frames (called by update).
    void setMeshCacheLimit(std::size_t frames) { cacheFrames_ = frames; }

    // Blocking readback of the records the draw reads for the object named `name` (the live
    // buffer after the effector pass, else the base buffer). Tests and tools only.
    [[nodiscard]] Result<std::vector<scene::InstanceRecord>> readInstanceRecords(const std::string& name);
    // ADR-1117: the window the generator kernel evaluated for `name` in the frame just recorded (empty
    // for a non-generator or an object not drawn).
    [[nodiscard]] scene::GeneratorWindow generatorWindow(const std::string& name) const;
    // Blocking readback of the last cull pass's per-level counts for the object named `name`.
    // Tests and tools only.
    [[nodiscard]] Result<CullCounts> readCullCounts(const std::string& name);
    // Blocking readback of the compacted visible list of one LOD level (ascending record indices).
    [[nodiscard]] Result<std::vector<std::uint32_t>> readVisibleIndices(const std::string& name, int level,
                                                                        bool shadowList = false);
    // Blocking readback of the rung the cull pass assigned every record of `name`: 0..lodCount-1,
    // or -1 for a record it rejected. This is `lodIndex`, the buffer cs_cull_classify writes and
    // the compaction reads, so it is the decision itself rather than a second account of it.
    //
    // `fresh` is false when the object's cull dispatches were not encoded in the frame just
    // recorded -- the whole object was provably rejected, or it has no cull state. The buffer then
    // still holds whatever the last frame that did run the pass left in it, and a tool that draws
    // it anyway is drawing history. The Visibility Lab paid a failing assertion to learn that about
    // `readVisibleIndices`; this says it in the return type instead.
    struct InstanceLevels {
        std::vector<int> level;
        bool fresh = false;
    };
    [[nodiscard]] Result<InstanceLevels> readLodLevels(const std::string& name);
    // Blocking readback of the drawIndexedIndirect args the draw will read for one LOD level:
    // {indexCount, instanceCount, firstIndex, baseVertex, firstInstance}. The bytes the draw
    // addresses, not the counts the cull pass believes it wrote -- since every object's args now
    // share one buffer, those are two different claims and only the first one draws anything.
    // Tests and tools only.
    // `shadowList` reads the shadow caster list's args instead of the camera's (ADR-287) -- the
    // bytes `drawShadow` addresses, which since the second list exists are different bytes.
    [[nodiscard]] Result<std::array<std::uint32_t, 5>> readIndirectArgs(const std::string& name, int level,
                                                                       bool shadowList = false);

private:
    void drawImpl(wgpu::RenderPassEncoder& pass, const scene::Scene& scene,
                  const std::function<wgpu::BindGroup(const scene::Material&)>& materialBindGroup,
                  bool depthOnly, bool shadowPass, bool refractPass = false);
    void drawBatch(wgpu::RenderPassEncoder& pass, const scene::Scene& scene,
                   const std::function<wgpu::BindGroup(const scene::Material&)>& materialBindGroup, bool depthOnly,
                   bool shadowPass); // ADR-2510
    bool refractionPhase_ = false;
    bool refractDepthLayDown_ = false; // ADR-1603: drawRefractive's first (depth-only) round
    bool refractionDispersion_ = true;  // ADR-1640

    struct Impl;
    std::unique_ptr<Impl> impl_;
    ProceduralStats stats_;
    std::size_t cacheFrames_ = 120;
    // ADR-146: false forces the cull ladder's dead zone to zero whatever the scene authored.
    bool lodHysteresisAllowed_ = true;
    float liveLodBias_ = 1.0f;
    float liveDrawDistance_ = 1.0f;
    int flatTierFromRung_ = -1; // ADR-155
    bool draftCity_ = false;    // ADR-2421
    bool plantsLean_ = true;
    bool draftCityBatch_ = true; // ADR-2510
    bool draftCityLights_ = false; // ADR-2515
};

} // namespace avgen::rendering
