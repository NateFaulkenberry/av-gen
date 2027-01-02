#pragma once

// Draws a scene::Scene with WebGPU (ADR-001). Frame = ordered passes:
//
//   1. compute: simulation, particles, procedural effectors/culling, SDF packing
//   2. cluster build (ADR-033): the 16x8x24 froxel grid of light indices
//   3. shadow depth passes (ADR-034): one per cascade / spot map into the shadow atlas
//   4. background: HDR colour cleared, background user-shader layers
//   5. depth prepass: opaque rasterised geometry and raymarched SDFs into the scene depth
//   6. linear depth: the depth buffer resolved to R32F for AO and contact shadows
//   7. GTAO (ADR-034): half-resolution horizon occlusion + bent normal, temporally reprojected
//   8. scene -> HDR + auxiliary targets (ADR-035): opaque PBR, procedural instances, SDF meshes,
//      the SDF raymarch pass, skybox, additive grid, particles, blended PBR
//   9. volumetric atmosphere -> HDR (ADR-032), debug geometry, post chain, tonemap
//
// The scene pass writes five colour targets at once: HDR radiance, normal + roughness, velocity,
// emission and identifiers (ADR-035). The caller owns the command encoder so it can append passes
// (UI) and submit; renderToImage() wraps that for tests and offline output.

#include "gpu/error_tally.hpp"
#include "core/error.hpp"
#include "core/time.hpp"
#include "core/wind.hpp"
#include "gpu/frame_timeline.hpp"
#include "gpu/readback.hpp"
#include "gpu/render_target.hpp"
#include "gpu/texture.hpp"
#include "gpu/transient_pool.hpp"
#include "rendering/draft.hpp"
#include "rendering/renderer_diagnostics.hpp"
#include "rendering/ao_renderer.hpp"
#include "rendering/shadow_mask_renderer.hpp"
#include "rendering/water_renderer.hpp"
#include "rendering/contact_answers.hpp"
#include "rendering/contact_marks.hpp"
#include "rendering/contact_map.hpp"
#include "rendering/mesh_wire_renderer.hpp"
#include "rendering/ribbon_renderer.hpp"
#include "rendering/ecosystem_renderer.hpp"
#include "rendering/cloud_renderer.hpp"
#include "rendering/environment_renderer.hpp"
#include "rendering/astral_renderer.hpp"
#include "rendering/shell_renderer.hpp"
#include "rendering/field_uniforms.hpp"
#include "world/effects/world_pulse.hpp"
#include "rendering/frame_overlay.hpp"
#include "rendering/glossy_ssr.hpp"
#include "rendering/light_data.hpp"
#include "rendering/material_programs.hpp"
#include "rendering/compiled_materials.hpp"
#include "rendering/particle_renderer.hpp"
#include "rendering/post_processor.hpp"
#include "rendering/temporal_effects.hpp"
#include "rendering/traced_frame.hpp"
#include "rendering/procedural_renderer.hpp"
#include "rendering/render_quality.hpp"
#include "rendering/representation.hpp"
#include "rendering/render_stats.hpp"
#include "rendering/sdf_renderer.hpp"
#include "rendering/shader_layer.hpp"
#include "rendering/shadow_renderer.hpp"
#include "rendering/skinning.hpp"
#include "scene/sky.hpp"
#include "rendering/simulation.hpp"
#include "rendering/spline_buffers.hpp"
#include "rendering/volume_renderer.hpp"
#include "rendering/debug_draw.hpp"
#include "rendering/distortion_renderer.hpp"
#include "scene/rebuild_deferral.hpp"
#include "scene/scene.hpp"
#include "rendering/surface_shaders.hpp"
#include "shaders/shader_layers.hpp"
#include "world/atmospherics.hpp"
#include "world/wave_effect.hpp"

#include "analysis/analyzer.hpp"
#include "assets/texture_compression.hpp"

#include <glm/glm.hpp>
#include <webgpu/webgpu_cpp.h>

#include <array>
#include <chrono>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace avgen::audio {
struct WaveformWindow;
}
namespace avgen::gpu {
struct PipelinePrime;
struct BackgroundPipeline;
}

namespace avgen::gpu {
class Context;
class ShaderLibrary;
} // namespace avgen::gpu


namespace avgen::rendering {

class EnvironmentProcessor;
struct SkyBuildJob;
struct EnvironmentSettings;

// Optional per-frame inputs for user shader layers.
struct ShaderFrameInputs {
    const shaders::ShaderLayerSet* layers = nullptr;
    const analysis::AnalysisFrame* frame = nullptr; // for the audio spectrum texture (may be null)
    // ADR-896: how far through the bar, 0..1, as the engine's meter has it (`Engine::barPhase`) --
    // the `frame.beat.w` a material program reads. Not derived from the analysis frame's beat
    // count here, which counted the first tracked beat as beat 1 and put every bar on beat 4.
    float barPhase = 0.0f;
    const audio::WaveformWindow* waveform = nullptr; // ADR-3395: for `audioWaveform`; null is silence
};

struct RenderStats {
    // ADR-1815: the lit features this frame's entity draws used (rendering/lit_features.hpp); 0x3FF = all of them.
    std::uint32_t litFeatures = 0x3FFu;
    double gpuFrameMs = -1.0; // -1 when timestamp queries are unavailable
    std::uint32_t drawCalls = 0;       // draws recorded by the camera-side passes
    std::uint32_t indirectDraws = 0;   // of the frame's draws, those sourced from a GPU buffer
    std::uint32_t emptyDraws = 0;      // indirect draws whose instance count was last read as zero
    std::uint32_t skippedDraws = 0;    // draws not recorded because the level has been empty
    std::uint32_t computeDispatches = 0; // compute passes encoded this frame, over every subsystem
    std::uint32_t shadowDraws = 0;     // draws recorded across every shadow view
    std::uint32_t waterBlendedCopyDraws = 0; // ADR-2022: blended meshes drawn a second time into the water's copy
    bool tracedOpaque = false; // ADR-2254: this frame's opaque surfaces came from a traced frame
    std::uint32_t gpuPasses = 0;       // render + compute passes the timeline measured
    std::uint64_t visibleInstances = 0; // procedural instances that survived culling
    std::uint64_t culledInstances = 0;
    std::uint64_t lodCounts[4] = {0, 0, 0, 0};
    // ADR-351: what the entity LOD selector did this frame. Separate from `lodCounts`, which is the
    // *procedural scatter's* ladder: the two answer the same question about different populations,
    // and folding them together would make "the tree demoted" and "eighty thousand ferns demoted"
    // one number nobody could read. All zero in a scene with no chain, which is every scene that
    // does not ask for one.
    struct EntityLod {
        std::uint32_t drawables = 0;       // entities whose mesh carries a chain
        std::uint32_t demoted = 0;         // of those, drawn below LOD0
        std::uint32_t changed = 0;         // rung differs from last frame's
        std::uint32_t held = 0;            // the dead zone kept them where they were
        std::uint64_t sourceTriangles = 0; // what LOD0 would have submitted for them
        std::uint64_t drawnTriangles = 0;  // what the chosen rungs did
        std::uint32_t rungs[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        [[nodiscard]] float ratio() const {
            return sourceTriangles == 0
                       ? 1.0f
                       : static_cast<float>(drawnTriangles) / static_cast<float>(sourceTriangles);
        }
    };
    EntityLod entityLod{};
    // Triangles the frame submitted: `geometry.camera.triangles` -- entity meshes, procedural
    // instances at the LOD levels the cull pass chose, and meshed SDFs -- plus the one-triangle
    // fullscreen draws (the skybox and the tone map) this field has always counted. It used to
    // fold in
    // `ProceduralStats::logicalTriangles` -- source triangles times every instance record, before
    // LOD and before culling -- which made Glowmere report 15.1 M triangles for a frame that
    // submitted a fraction of that, and made every LOD or culling change invisible to the one
    // geometry number anybody reads (ADR-077). The pre-cull figure is still there, under a name
    // that says what it is: `geometry.logicalTriangles`.
    //
    // Particles and raymarched SDFs are not in it: they are billboards and fullscreen boxes whose
    // cost is fragments, not vertices, and "two triangles per raymarched object" says nothing true
    // about either. Their draws are still in `drawCalls`. `geometry` below excludes the fullscreen
    // triangles as well, for the same reason -- a geometry budget that moves when the resolution
    // changes is not a geometry budget -- so the two differ by however many fullscreen draws the
    // frame made, which is one or two.
    std::uint32_t triangles = 0;
    // ADR-077. The full geometry split -- what the world contains against what each class of pass
    // was handed -- and the CPU and state counters that go with it. `triangles` above is
    // `geometry.camera.triangles`, kept because the editor status line and the profile capture
    // read it by that name.
    GeometryCounters geometry;
    StateChangeCounters state;
    CpuFrameBreakdown cpu;
    // Entities selected as shadow casters this frame, before each cascade culls its own. Draws
    // are `shadowDraws`: one caster drawn into two cascades is one caster and two draws.
    std::uint32_t shadowCasters = 0;
    // Passes whose caller did not say whether they were render or compute, so `state.renderPasses`
    // and `state.computePasses` do not cover them. Non-zero means the pass split is a floor.
    std::uint32_t unclassifiedPasses = 0;
    std::uint32_t entities = 0;
    // Lights written into the *uniform fallback* array, which is `kMaxLights` = 8 long. It is not
    // the scene's light count and never was: Glowmere shades with 230 and this field reads 8,
    // because it is counting slots in an array whose size is the cap. `shadedLights` below is the
    // number the question "how many lights is this frame paying for" is actually asking about.
    std::uint32_t lights = 0;
    // Every enabled light the frame shaded with: directional (evaluated per fragment) plus local
    // (routed through the froxel grid). `clusteredLights` is the local half.
    std::uint32_t shadedLights = 0;
    std::uint32_t directionalLights = 0;
    std::uint32_t textures = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool ibl = false;
    ParticleStats particles;
    ProceduralStats procedural; // ADR-023; its draws/triangles are also folded into the totals
    SdfStats sdf;               // ADR-027; its draws/triangles are also folded into the totals
    VolumeStats volume;         // ADR-032; the raymarched atmosphere (steps 0 = off)
    VolumetricLightStats volumetricLight; // ADR-2210; the froxel grid (active false = off, decline says why)
    ShadowStats shadows;        // ADR-034; cascades and spot maps rendered this frame
    AoStats ao;                 // ADR-034; ground-truth ambient occlusion
    ShadowMaskStats shadowMask; // ADR-087; the half-resolution directional shadow mask
    std::uint32_t clusteredLights = 0; // lights that went through the froxel grid (0 = fallback path)
    bool clusterRankOrder = false;     // ADR-2515: the froxel lists were written best first (the Draft city's lights)
    // ADR-114. How hard the froxel grid was worked this frame -- only when
    // `SceneRenderer::setClusterStatsEnabled(true)`, because it is a CPU replica of the cluster
    // compute pass and running it inside a measured frame perturbs the wall clock. `haveClusters`
    // is how a reader tells "not measured" from "an empty grid".
    ClusterOccupancy clusters;
    bool haveClusters = false;
    SimulationStats simulation; // ADR-032; the simulated grid fields stepped this frame
    FieldAudioStats fieldAudio; // ADR-1116; the audio ring audio fields read
    SkinningStats skinning;     // ADR-086; the skinned rigs whose palettes reached the GPU
    PostStats post;
    TemporalStats temporal;     // ADR-410; ring occupancy, settling state, and what it costs
    std::uint32_t transientTextures = 0;
    std::uint32_t contactPresses = 0; // ADR-3235: drawn into the contact map this frame, both layers
    std::uint32_t contactMarks = 0; // ADR-3247: drawn into the maps this frame
    std::uint64_t contactMarkBytes = 0; // what the maps hold; none until something is marked
    std::uint32_t contactGlows = 0, contactRipples = 0, contactBursts = 0, contactSpecks = 0; // ADR-3238: drawn this frame
    std::uint32_t waves = 0; // ADR-207/702: surface-wave records in the frame block this frame
    std::uint32_t comets = 0;       // ADR-230: comets live in the frame block this frame
    std::uint32_t auroras = 0;      // ADR-230: auroras live in the frame block this frame
    bool fogSkyMap = false;         // ADR-918: the fog's sky map was rebuilt and read this frame
    // ADR-912: the cuts this renderer has dropped its motion history for, over its life -- one per
    // change of `Scene::camera.cutSerial`. Cumulative, not per frame, so a log or a test can read it
    // after the fact.
    std::uint32_t cameraCuts = 0;
};

constexpr std::uint32_t kMaxLights = 8; // the uniform fallback path (ADR-033); clustered has no such limit

// Which auxiliary target the debug view displays over the frame (ADR-035).
// The auxiliary targets, shown one at a time full-screen before tone mapping (ADR-035), plus the
// depth readings Phase 4.4 asks for. `Depth` is the compressed display the engine has always had --
// an exponential ramp, legible across a whole scene and useless for reading a number off. The three
// after it are the ones a forensic question needs: metres against the far plane, where the depth
// buffer has silhouettes, and the selected object's own depth with everything else removed.
// Overdraw and FragmentDensity (ADR-115) are the fragment-density diagnostics: how many times each
// pixel was shaded, not what a visible surface looks like. They are backed by their own opt-in
// counting pass (overdraw_count.wgsl) rather than by a target every frame writes -- see that file's
// header for why a fragment shader that counts cannot be part of the normal path.
enum class AuxDebugView : std::uint8_t {
    None,
    Normal,
    Roughness,
    Velocity,
    Emission,
    Ids,
    Occlusion,
    Depth,
    LinearDepth,
    DepthEdges,
    ObjectDepth,
    Overdraw,
    FragmentDensity,
    // ADR-410. APPENDED, not inserted: `shaders/aux_debug.wgsl` dispatches on the raw enum
    // ordinal, so putting a new view anywhere but the end silently renumbers every mode after it.
    //
    // Unlike its neighbours this one is not an ADR-035 target -- it is a picture of the temporal
    // ring itself, drawn by `TemporalEffects::encodeDebugView` from a texture array the aux debug
    // bind group does not carry. It is in this enum anyway because this enum is how a debug view
    // is *named*, and a view with no name is reachable only by editing code.
    TemporalHistory,
};
[[nodiscard]] const char* auxDebugViewName(AuxDebugView view);

// GPU-side mirrors of the WGSL uniform structs in shaders/common.wgsl and tonemap.wgsl.
struct LightUniform {
    glm::vec4 positionType;
    glm::vec4 directionRange;
    glm::vec4 colorIntensity;
    glm::vec4 cone; // x = cos(outer), y = 1/(cos(inner)-cos(outer)), z = volumetric strength, w = 0
};
static_assert(sizeof(LightUniform) == 64);

// Mirrors `AuxDebugUniforms` in shaders/aux_debug.wgsl.
struct AuxDebugUniforms {
    glm::vec4 info;  // x = mode, y = scale, zw = target size
    glm::vec4 depth; // x = near, y = far, z = selected pick id (-1 for none), w = 0
};
static_assert(sizeof(AuxDebugUniforms) == 32);

struct FrameUniforms {
    glm::mat4 viewProj;
    glm::mat4 invViewProj;
    glm::mat4 prevViewProj;   // ADR-035: last frame's, for velocity and temporal reprojection
    glm::vec4 cameraPos;
    glm::vec4 cameraRight;    // xyz = camera right axis (world), for billboards; ADR-1807: w = tan(half horizontal FOV)
    glm::vec4 cameraUp;       // xyz = camera up axis (world); ADR-1807: w = tan(half vertical FOV)
    glm::vec4 cameraForward;  // xyz = camera view axis (world), w = 0; view depth for the froxel grid
    glm::vec4 params;
    glm::vec4 envParams;
    glm::vec4 skyParams;
    glm::vec4 skyExtra;       // ADR-036: x = 1 when the IBL is the procedural sky, y = draw it as
                              // the background; ADR-049: z = sky (background) intensity,
                              // w = how much of the sky reaches the bloom mask
    // Where the sky puts its sun or moon: xyz = the direction *towards* it, w = 1 when there is
    // one to draw. The background pass used to take this from `lights[0]`, which is whichever light
    // happened to be first in the scene and not necessarily the key -- so the disc it drew and the
    // one the sky itself contains ended up in two different places, and Glowmere showed two moons.
    glm::vec4 skySun{0.0f, 1.0f, 0.0f, 0.0f};
    glm::vec4 fogParams;      // rgb = fog colour, w = density (0 = off)
    glm::vec4 fogHeight;      // ADR-058: x = layer top (m), y = falloff per metre above it,
                              // z = how much of that layer the surface fog sees, w = 0
    glm::vec4 styledSky;      // ADR-058: rgb = styled ambient towards +Y, w = the AO floor
    glm::vec4 styledGround;   // ADR-058: rgb = styled ambient towards -Y; ADR-1492: w = 1 when the velocity target is unread
    glm::vec4 audio;          // ADR-030 material inputs: rms, bass, mid, treble
    glm::vec4 audioBands;     // lowMid, highMid, spectral centroid, flux
    glm::vec4 beat;           // beat phase 0..1, pulse (1 - phase), onset strength, bar phase
    glm::vec4 clusterParams;  // xyz = froxel grid dimensions, w = 1 when the clustered path is on
    glm::vec4 clusterDepth;   // x = slice scale, y = slice bias, z = near, w = far
    glm::vec4 lightCounts;    // x = directional lights (always shaded), y = total lights, z = stylized, w = ADR-1818 multi-scatter
    glm::vec4 shadowParams;   // x = atlas resolution, y = PCF radius (texels), z = contact steps, w = contact length
    glm::vec4 aoParams;       // x = strength, y = 1 when AO is on, zw = the AO texture size
    glm::vec4 targetSize;     // x = width, y = height, z = 1 / width, w = 1 / height
    // ADR-087: x = 1 when the half-resolution shadow mask was built this frame, y = how many
    // leading directional lights it covers (0..3), zw = its size in texels.
    glm::vec4 shadowMaskParams;
    // ADR-133: material tiers. x = the tier every draw shades at (0 full, 1 reduced lights,
    // 2 flat); y = tier 1's local-light budget; z = tier 2's; w = 0. Frame-global rather than per
    // draw because ObjectUniforms has no free lane -- see ADR-135.
    glm::vec4 materialTier{0.0f};
    // ADR-055: the wind field, packed by wind::packWind. Frame-global because the air is; the
    // shadow views copy the whole block, so a swaying plant and its shadow cannot disagree.
    wind::WindUniforms wind;
    LightUniform lights[kMaxLights];
    // ADR-207/702: the surface waves this frame. Appended *after* `lights` so no offset above moved,
    // and frame-global for the same reason the wind is -- a phenomenon propagating through the
    // world is a property of the world, and the shadow views copy the whole block.
    // x = how many of `effects` are live; the rest of the vector is spare.
    glm::vec4 waveCount{0.0f};
    world::WaveGpu waves[world::kMaxGpuWaves];
    // ADR-230: the atmospheric effects this frame. Appended after the surface waves for the same
    // reason those were appended after `lights` -- no offset above moves -- and frame-global for the
    // same reason again: the sky is a property of the world, not of a draw.
    // x = live comets, y = live auroras, z = tail march samples (the §12 quality control), w = 0.
    glm::vec4 atmosCount{0.0f};
    world::CometGpu comets[world::kMaxGpuComets];
    world::AuroraGpu auroras[world::kMaxGpuAuroras];
    world::SkyGroundGpu skyGround;
    // ADR-345: the analytic sky's own parameters, so the background pass can evaluate it directly
    // instead of sampling whatever cube the IBL happens to be built from. Appended at the very end
    // for the same reason `atmosCount` was appended after the surface waves: no offset above moves,
    // so every other pass's view of this block is byte-identical to what it was.
    //
    // Before this, "which thing lights the scene" and "which thing is drawn behind it" were one
    // choice: with an environment map bound the skybox *is* that map's cube, and a scene wanting
    // HDRI lighting under a procedural sky had no way to ask for it. `skySunRadiance.w` is that
    // ask, and it is off unless a scene sets it.
    glm::vec4 skyZenithColor{0.0f};   // rgb = zenith, w = haze width
    glm::vec4 skyHorizonColor{0.0f};  // rgb = horizon, w = sun angular radius (radians)
    glm::vec4 skyGroundColor{0.0f};   // rgb = below the horizon, w = sun glow width
    glm::vec4 skySunRadiance{0.0f};   // rgb = sun/moon colour, w = 1 when the analytic sky is drawn
    // ADR-379: the cosmic vortex's light on the surfaces above it. Appended last for the reason
    // every block before it was: no offset above moves, so every other pass's view of this
    // structure is byte-identical. `w` of the second is the gate -- zero and the surface shader
    // returns before it reads the first.
    glm::vec4 vortexGlow{0.0f};       // xyz = mouth centre in world space, w = mouth radius
    glm::vec4 vortexGlowColor{0.0f};  // rgb = radiance, w = intensity (0 = no vortex)
    // ADR-568 (§7): the height layer's shape, for the surface fog's analytic integral. Appended
    // last for the reason every block before it was -- no offset above moves, so every other
    // pass's view of this structure is byte-identical and none of the `offsetof` assertions
    // below change. x = fogUpperDensity, y = fogHeightCurve, w = 0.
    // ADR-715: z = fogGroundFollow, forced to 0 when the scene has no terrain -- so a scene with no
    // ground to follow takes the flat branch and is the frame it always was.
    glm::vec4 fogShape{0.0f};
    // ADR-715: where the terrain height texture (group 0 binding 12) sits in the world, as
    // `world::TerrainGround::map0/map1`. Appended last, for the reason every block above was.
    glm::vec4 terrainMap0{0.0f}; // world origin xz, 1 / spacing xz
    glm::vec4 terrainMap1{0.0f}; // height scale, height offset, fade metres, 1 when there is a terrain
    // ADR-717: x = fogPooling, forced to 0 when the scene has no terrain; yzw = 0. The march reads
    // this lane too (volume.wgsl), so the surface fog and the march cannot be handed different
    // pooling. Appended after the terrain lanes.
    glm::vec4 fogPool{0.0f};
    // Effect Library Wave 2: the Stars effect's field (world/effects/star_field.hpp), appended last.
    // starsA.x = 0 is the background pass's own fixed field, exactly as before any Stars instance.
    glm::vec4 starsA{0.0f}; // x = on, y = density, z = brightness (envelope folded in), w = magnitude slope
    glm::vec4 starsB{0.0f}; // x = colour spread, y = twinkle, z = twinkle rate, w = horizon fade
    glm::vec4 starsC{0.0f}; // x = band, y = band tilt, z = daylight hiding, w = seconds (wrapped)
    // ADR-918: the surface fog's colour from the sky. x = `Environment::fogSky` (0 = the constant
    // fog colour, and the shader does not touch the sky map), y = the sky is drawn behind the world,
    // z = the distance at which the fog is fully the sky's colour (metres, > 0), w = 0. Appended
    // last, for the reason every block above was.
    glm::vec4 fogSky{0.0f};
    // ADR-1070: the live background draws the procedural sky from this frame's values rather than
    // from its lighting cube, which a live sky rebuilds at a capped rate. x = 1 when it does,
    // y = the sun's intensity, z = the sky's intensity (the cube's own factor; params.w is applied
    // on top, as the cube path applies it), w = the sun disc's floor radius (one and a half
    // texel of the source cube). All zero offline: the background reads the cube, as it always has. Appended last.
    glm::vec4 skyLive{0.0f};
    // ADR-1151: the reflection-only light bands (scene::ReflectionBandLanes). All zero unless the scene
    // authored `environment.bands`: bandsSoft2.w is the lit shader's gate. Appended last.
    glm::vec4 bandsInfo{0.0f};  // strips, phase, gain, rotation
    glm::vec4 bandsSoft{0.0f};  // soft box key direction xyz, intensity
    glm::vec4 bandsSoft2{0.0f}; // falloff, sky fill, 0, 1 = on
    glm::vec4 bandsRate{0.0f};  // dash rates of the strips
    std::array<glm::vec4, 8> bands{};
    // ADR-1864: the analytic sky's cirrus layer (scene::packSkyCirrus). All zero when the sky has none. Appended last.
    glm::vec4 skyCirrus0{0.0f};
    glm::vec4 skyCirrus1{0.0f};
    glm::vec4 skyCirrus2{0.0f};
    glm::vec4 skyCirrus3{0.0f};
    glm::vec4 skyCirrus4{0.0f}; // ADR-1865: bands, band width, the cube's share, the sky's intensity
    // ADR-1870: the projection's depth mapping, so a depth-buffer value turns into a view distance without unprojecting
    // through invViewProj: view depth = x / ((1 - depth) + y). x = -proj[3][2], y = -(proj[2][2] + 1), both taken in
    // double from the matrix the frame was drawn with. Appended last.
    glm::vec4 depthRange{0.0f};
    // ADR-1873: the world-space data mosh (scene::packCorruption; shaders/corruption.wgsl). All zero unless a scene
    // authored `corruption`; corruption0.w = 1 is the gate. Appended last.
    glm::vec4 corruption0{0.0f};
    glm::vec4 corruption1{0.0f};
    glm::vec4 corruption2{0.0f};
    glm::vec4 corruption3{0.0f};
    glm::vec4 corruption4{0.0f};
    glm::vec4 corruption5{0.0f};
    glm::vec4 corruption6{0.0f};
    glm::vec4 corruption7{0.0f};
    glm::vec4 corruption8{0.0f};
    glm::vec4 corruption9{0.0f}; // Moon polish: x = the floor (world y) below which nothing is displaced, y = front reach
    glm::vec4 aoFade{0.0f};      // ADR-1951: x = start, y = end of the AO distance fade (end <= start = off); z = the
                                 // horizon fill (Environment::horizonFill)
    glm::vec4 waterColumn{0.0f}; // ADR-1910: x = the water surface (world y), yzw = downwelling absorption per metre
    glm::vec4 tileGlow{1.0f};    // ADR-1963: environment.tileDynamics.glow, the `tileGlow` material input
    glm::vec4 landingGlow{0.0f}; // ADR-1960: the landing glow's colour x gain (rgb) and gain (w)
    glm::vec4 keyLightDirection{0.0f, 1.0f, 0.0f, 0.0f}; // ADR-1967: xyz towards the key light, w = 1 when one is up
    glm::vec4 keyLightColor{0.0f};                        // rgb = its colour x intensity, w = its luminance
    glm::vec4 skyAmbient{0.0f}; // rgb = the analytic sky's mean of zenith and horizon x intensity, w = 1 when drawn
    // ADR-2008: the beach balls' impacts (shaders/common.wgsl FrameUniforms has the layout)
    glm::vec4 ballGlow{0.0f};
    glm::vec4 ballSpark{0.0f};
    glm::vec4 ballFx{0.0f};
    glm::vec4 ballFx2{0.0f};
    std::array<glm::vec4, 16> ballImpacts{};
    glm::vec4 skyTint{1.0f};     // ADR-2103: rgb multiplies the visible sky (Environment::skyTint), w = 0
    // ADR-2124: the travelling fronts (world::PulseFrame): x = count; then four vec4s a front (world_pulse.hpp)
    glm::vec4 pulseInfo{0.0f};
    std::array<glm::vec4, 4 * world::kMaxPulseFronts> pulses{};
    glm::vec4 contactMap{0.0f};  // ADR-3235: ContactMap::lane()
    glm::vec4 contactBounds{0.0f}; // ADR-3235: ContactMap::bounds()
    glm::vec4 contactGlow{0.0f}; // ADR-3238: ContactAnswersRenderer::lane()
    glm::vec4 contactGlowBounds{0.0f}; // ADR-3238: ContactAnswersRenderer::bounds()
    glm::vec4 contactMarks{0.0f}; // ADR-3247: ContactMarksRenderer::lane()
    glm::vec4 contactMarkBounds{0.0f}; // ADR-3247: ContactMarksRenderer::bounds()
    // ADR-3461: a lightning flash in the sky. flashSky.rgb = colour x amount (0 = none), w unused; flashFrom.xyz = the
    // direction from the camera to the flash, w unused.
    glm::vec4 flashSky{0.0f};
    glm::vec4 flashFrom{0.0f};
    glm::vec4 portalClip{0.0f};  // Gate C 2: scene::Scene::portalClip (last: the shadow views zero it)
};
// 192 matrices + 368 of vec4 blocks + 64 wind + 512 lights + 16 + 16x144 surface waves (ADR-981). The middle
// term grew by one vec4 when `skySun` was added; this assert is what caught the WGSL side needing
// the same field in the same place, which is the whole reason it is written as a sum rather than a
// number.
static_assert(sizeof(FrameUniforms) == 192 + 384 + 64 + 512 + 16 + 224 * world::kMaxGpuWaves + // ADR-1662: 144 -> 208; ADR-1663: -> 224
                                       16 + 160 * world::kMaxGpuComets + 288 * world::kMaxGpuAuroras + 48 + // ADR-1641: 240 -> 272; ADR-1652: -> 288
                                       64 + // ADR-345: four vec4s of analytic sky
                                       32 + // ADR-379: two vec4s of vortex glow
                                       16 + // ADR-568: one vec4 of height-fog shape
                                       32 + // ADR-715: two vec4s of terrain height placement
                                       16 + // ADR-717: one vec4 of fog pooling
                                       48 + // Wave 2: three vec4s of star field
                                       16 + // ADR-918: one vec4 of fog-from-sky
                                       16 + // ADR-1070: one vec4 of the live sky
                                       192 + // ADR-1151: twelve vec4s of reflection bands
                                       80 + // ADR-1864/1865: five vec4s of cirrus
                                       16 + // ADR-1870: one vec4 of depth range
                                       160 + // ADR-1873: ten vec4s of corruption
                                       16 + // ADR-1951: the AO distance fade
                                       16 + // ADR-1910: one vec4 of water column
                                       16 + // ADR-1963: the tile glow gains
                                       16 + // ADR-1960: the landing glow
                                       48 + // ADR-1967: the key light (direction, colour) and the sky ambient
                                       64 + 256 + // ADR-2008: the beach balls' impacts
                                       16 + // ADR-2103: the visible sky's tint
                                       16 + 64 * world::kMaxPulseFronts + // ADR-2124: the travelling fronts
                                       32 + // ADR-3235: where the contact map lies, and where anything is pressed in it
                                       32 + // ADR-3238: where the glow map lies, and where anything glows in it
                                       32 + // ADR-3247: where the mark maps lie, and where anything is marked in them
                                       32 + // ADR-3461: a lightning flash in the sky (colour, direction)
                                       16); // Gate C 2: the portal clip plane, last
static_assert(offsetof(FrameUniforms, portalClip) == sizeof(FrameUniforms) - 16); // ShadowRenderer zeroes it
static_assert(offsetof(FrameUniforms, viewProj) == 0);
static_assert(offsetof(FrameUniforms, invViewProj) == 64);
static_assert(offsetof(FrameUniforms, prevViewProj) == 128);
static_assert(offsetof(FrameUniforms, cameraPos) == 192);
// ADR-034 / the Shadow Lab: `ShadowRenderer::upload` overwrites these two lanes per shadow view so
// a camera-facing impostor faces the light it is being rasterised from. The offsets live there as
// named constants and are checked here, where the struct is.
static_assert(offsetof(FrameUniforms, cameraRight) == ShadowRenderer::kFrameCameraRightOffset);
static_assert(offsetof(FrameUniforms, cameraUp) == ShadowRenderer::kFrameCameraUpOffset);
static_assert(offsetof(FrameUniforms, params) == 256);
static_assert(offsetof(FrameUniforms, shadowMaskParams) == 544);
static_assert(offsetof(FrameUniforms, materialTier) == 560);
static_assert(offsetof(FrameUniforms, wind) == 576);
static_assert(offsetof(FrameUniforms, lights) == 640);
static_assert(offsetof(FrameUniforms, waveCount) == 1152);
static_assert(offsetof(FrameUniforms, waves) == 1168);
static_assert(offsetof(FrameUniforms, atmosCount) == 4752); // ADR-981: 16 waves, +1152; ADR-1662: 208-byte waves, +1024
static_assert(offsetof(FrameUniforms, comets) == 4768);
static_assert(offsetof(FrameUniforms, auroras) == 5728);
// ADR-939: 3744 + 2 x 16 (ADR-981: +1152 for the eight more wave slots). The aurora block grew one vec4 (its glints' depth), so everything after
// `auroras` moved by one vec4 per aurora; the WGSL mirror moved with it (test_renderer_layout_guards).
// ADR-1641: + 2 x 32 (two vec4s of ribbons per aurora). ADR-1652: + 2 x 16 (the ribbons' pulse). ADR-1662: + 1024
// (each of the 16 wave records carries a path chain of four vec4s).
static_assert(offsetof(FrameUniforms, skyGround) == 6304); // ADR-1663: + 256 (a vec4 more per wave)

struct ObjectUniforms {
    glm::mat4 model;
    glm::mat4 normalMatrix;
    glm::mat4 prevModel; // ADR-035: last frame's model matrix, for the velocity target
    glm::vec4 baseColor;
    glm::vec4 emissive;
    glm::vec4 material;
    glm::vec4 flags;
    glm::vec4 ids; // x = object id (its index in the scene's list; the ADR-030 `objectId` input),
                   // y = material id, z = bloom weight of this object's emission,
                   // w = the skinned joint count. ADR-135: there is no free lane here for a
                   // per-draw material tier, which is why ADR-133's tier is frame-global.
    // ADR-360: mesh wind. `windShape.y` is the gate and the amplitude at once; zero means
    // `meshWindOffset` returns early and the draw is byte-identical to one from before this
    // existed. Every entity of one body carries the SAME origin and extent -- that sharing is what
    // makes the deformation continuous across meshes that touch, and it is why these live here
    // rather than being derived per mesh from its own bounds.
    glm::vec4 windOrigin{0.0f}; // xyz = the body's root in world space, w = 1 / body height
    glm::vec4 windShape{0.0f};  // x = 1 / body radius, y = strength (0 = off), z = branch influence,
                                // w = foliage influence
    glm::vec4 windTune{0.0f};   // x = trunk influence, y = leaf flutter, z = response lag (s),
                                // w = the previous frame's time
    // ADR-376: tree energy and canopy shimmer, sharing the wind body's frame above. energy0.x and
    // energy3.x are the two gates; both zero means the fragment stage returns immediately.
    glm::vec4 energy0{0.0f};    // intensity, pulse speed, pulse width, propagation speed
    glm::vec4 energy1{0.0f};    // root, trunk, branch, canopy share
    glm::vec4 energy2{0.0f};    // noise amount, noise scale, noise speed, bloom contribution
    glm::vec4 energy3{0.0f};    // shimmer intensity, speed, scale, variation
    glm::vec4 energyA{0.0f};
    glm::vec4 energyB{0.0f};
    // ADR-703 (FXL, world/effects/entity_fx.hpp): the per-entity effect lanes. These are the first
    // two of the 96 padding bytes ADR-135 recorded as "no free lane" and left to the object-layout
    // work it called Phase E; that work has not landed, and FXL is the consumer that needed them, so
    // it takes them here and says so. Four vec4s of padding remain. Zero on every entity no lane
    // effect touches: `fxA.z == 0` is the lit shader's uniform early-out, so such a draw is
    // byte-identical to one from before these existed.
    glm::vec4 fxA{0.0f}; // x = emission gain, y = bloom share, z = flags, w = record index in `entityFx`
    glm::vec4 fxB{0.0f}; // rgb = tint on the material's own emission, w = 0
    // ADR-903/905: the object's own emission lane, the third of the padding vec4s. x = gain, y = hue
    // rotation in turns, zw = 0. Applied by `pbr_shade.wgsl` AFTER the material program and after the
    // FXL lanes, to everything the surface emits -- the one place a node's `emissiveBoost`, a part's
    // `emissiveGain` and a scatter layer's `emissionGain`/`hueOffset` reach a surface, whatever kind
    // of drawable it is (entity, procedural object and every part of it, SDF). Unlike `fxA` it is not
    // the effect system's: FXL is rebuilt from effect instances every frame and gates on a flag,
    // while this is the node's own value and is always on. (1, 0) is the identity, so a draw that
    // keeps the default is the draw it was before this existed.
    glm::vec4 emission{1.0f, 0.0f, 0.0f, 0.0f};
    // ADR-1071: the material's cel lighting, the last three padding vec4s (the struct now fills its
    // 512-byte slot; ADR-1143's `optics` below grew kObjectStride to 768). toon0.x is the gate: 0 (every
    // material that does not ask for it) and the lit shader never enters the toon branch. Packed by
    // rendering/toon_pack.hpp; read by `shadeSurface` in pbr_shade.wgsl and `evaluateLight`.
    glm::vec4 toon0{0.0f}; // x = lit bands (0 = off), y = edge softness, z = terminator, w = highlight strength
    glm::vec4 toon1{0.0f}; // rgb = shadow tone (shadowColor x ambient), w = rim width
    glm::vec4 toon2{0.0f}; // rgb = rim colour x intensity, w = highlight size
    // ADR-1143: the material's thin film and anisotropy, packed by rendering/optics_pack.hpp. The first
    // lane past ADR-1071's 512 bytes, so kObjectStride grew from 512 to 768 (the next dynamic-offset
    // multiple); 15 vec4s of room remain in the slot. x == 0 and z == 0 are the shader's two gates, so
    // every material that does not ask shades exactly as before.
    glm::vec4 optics{0.0f}; // x = film thickness (nm, 0 = off), y = film ior, z = anisotropy strength
                            // (-1..1, 0 = off), w = anisotropy rotation (radians)
    // ADR-1603: screen-space refraction (rendering/optics_pack.hpp packRefraction). x == 0 is off, and only
    // procedural draws read it: x = strength (UV per unit view-space normal), y = opacity, z = thickness (m);
    // refraction1.rgb = absorption per metre. ADR-1640: w = dispersion (0 = the single read).
    glm::vec4 refraction0{0.0f};
    glm::vec4 refraction1{0.0f};
    // ADR-1873: x = 1 when the frame's corruption displaces this entity, y = its echo copy (0 the surface itself).
    glm::vec4 corrupt{0.0f};
    // A model swaying as one tree (scene::Entity::Sway): the species response wind::motionResponse resolves per draw,
    // and the model's one bend frame. swayGain.w is the gate; 0 and `meshSwayOffset` returns before reading the rest.
    glm::vec4 swayRoot{0.0f};   // xyz = the model's root in world space, w = its height (m)
    glm::vec4 swayGain{0.0f};   // x = steady gain, y = gust gain, z = flutter gain, w = 1 when it sways
    glm::vec4 swayTiming{0.0f}; // x = delay (s), y = flutter omega (rad/s), z = bend curve, w = bend limit
    glm::vec4 swayRandom{0.0f}; // the model's four randoms; w = amplitude variance
    // ADR-3147: the material's height map (rendering/height_pack.hpp packHeight). x = depth in metres (0 = off), y = the
    // view march's most steps, z = the shadow march's steps. Read only with texture-mask bit 32 set. ADR-3150: or, with
    // bit 64, a terrain's relief (rendering/height_pack.hpp packRelief): x = its deepest layer's depth, y and z the same.
    glm::vec4 height{0.0f};
    // Morph targets (pbr_skinned.wgsl `morphVertex`), on a skinned draw only. x = the mesh's first offset in the morph
    // buffer (vec4s), y = its vertex count, z = its active-target record in the rig's slice (mat4s; the next one is last
    // frame's), w = 1 when it morphs. w = 0 everywhere else, and the vertex stage takes no morph branch.
    glm::vec4 morph{0.0f};
    // ADR-3235: a plant that leans when something passes: x = Entity::Press::give (0 = it does not), y = its root's height
    // and z = its own: in the world for a mesh, in the source's space (as windPlant) for copies.
    // w = 1: contacts leave no marks on it (ADR-3247, Entity::unmarked).
    glm::vec4 press{0.0f};
    // ADR-3259: xy = the root's world xz for a mesh (a copy has its own), z = the plant's half width: in metres for a mesh,
    // in the source's space for copies.
    glm::vec4 pressRoot{0.0f};
};
static_assert(sizeof(ObjectUniforms) == 704);
static_assert(offsetof(ObjectUniforms, morph) == 656);
static_assert(offsetof(ObjectUniforms, model) == 0);
static_assert(offsetof(ObjectUniforms, normalMatrix) == 64);
static_assert(offsetof(ObjectUniforms, prevModel) == 128);
static_assert(offsetof(ObjectUniforms, baseColor) == 192);
static_assert(offsetof(ObjectUniforms, emissive) == 208);
static_assert(offsetof(ObjectUniforms, material) == 224);
static_assert(offsetof(ObjectUniforms, flags) == 240);
static_assert(offsetof(ObjectUniforms, ids) == 256);
static_assert(offsetof(ObjectUniforms, windOrigin) == 272);
static_assert(offsetof(ObjectUniforms, windShape) == 288);
static_assert(offsetof(ObjectUniforms, windTune) == 304);
static_assert(offsetof(ObjectUniforms, energyB) == 400);
static_assert(offsetof(ObjectUniforms, fxA) == 416);
static_assert(offsetof(ObjectUniforms, fxB) == 432);
static_assert(offsetof(ObjectUniforms, emission) == 448);
static_assert(offsetof(ObjectUniforms, toon0) == 464);
static_assert(offsetof(ObjectUniforms, toon2) == 496);
static_assert(offsetof(ObjectUniforms, optics) == 512);

struct TonemapUniforms {
    float exposure;
    float operatorId;
    float vignette;
    float grain;
    float size[2];
    float seed;
    float chromaRetention;
    float upscale[4]; // ADR-1607: x = the spatial upscaler on (a smaller scene target), y = sharpness;
                      // z = ADR-1977's output dither in 8-bit steps (0 = off)
};
static_assert(sizeof(TonemapUniforms) == 48);

// Image-based-lighting inputs shared by the PBR and skybox passes.
struct IblResources {
    wgpu::TextureView irradiance;  // cube
    wgpu::TextureView prefiltered; // cube, mips by roughness
    wgpu::TextureView brdfLut;     // 2D RG
    // ADR-049: the source equirect itself, mipped, kept resident so the background pass can read
    // the sky at its own resolution. Null for a procedural sky, which has no map behind it.
    wgpu::TextureView background;
    std::uint32_t prefilteredMips = 1;
    // ADR-919: the faces the chain was built at -- what the tier's floor actually reached.
    std::uint32_t sourceCubeSize = 0;
    std::uint32_t prefilteredSize = 0;
    bool valid = false;
    bool fromSky = false; // ADR-036: synthesised from the procedural sky, not from an HDR map
};

// ADR-3124: compressed material textures. Off by default (offline renders, stills, tests: every texture is RGBA8 and a
// frame never changes because an encode finished); Studio's interactive renderer turns it on.
struct TextureCompressionSettings {
    bool enabled = false;
    std::filesystem::path cacheDir; // the project's hidden cache folder; empty = results kept in memory only
    bool encodingAllowed = true;    // false while a show runs: cached files are still used, nothing new is encoded
    assets::CompressionQuality quality = assets::CompressionQuality::Medium;
    [[nodiscard]] bool operator==(const TextureCompressionSettings&) const = default;
};
struct TextureCompressionStats {
    std::uint32_t materialTextures = 0;   // non-HDR textures uploaded for materials
    std::uint32_t compressedTextures = 0; // of those, on the GPU as ASTC
    std::uint32_t eligibleTextures = 0;   // of those, compressible on this device (the rest stay RGBA8)
    std::uint64_t materialTextureBytes = 0; // what the material textures and the program arrays hold on the GPU
    std::uint32_t programArraysCompressed = 0; // of the two program-texture arrays (terrain ground, program maps), ASTC
    std::size_t pending = 0;                // encodes or cache reads not yet finished
};

// The mip chains of one state of a scene's textures, built on worker threads (ADR-3374).
struct SceneMips;

// ADR-3452: a window's preparation of a scene it has not drawn yet.
struct WorldPrep;

// ADR-3452: how far a preparation stands. Counts only; the log and the tests read them.
struct WorldPrepStats {
    std::size_t textures = 0;   // of the scene
    std::size_t uploaded = 0;   // on the GPU so far
    std::size_t chainsBuilt = 0; // mip chains handed to the workers, over the whole preparation
    std::uint64_t bytes = 0;    // GPU memory of the uploaded textures
};

class SceneRenderer;

// The pipelines a renderer of `shaders` will need, compiled before one is made, without the calling thread waiting for
// any of them. A render's shaders compile to other pipelines than the live view's, so a render job stepped by a window's
// frame loop, and the Director's stills, do this first.
class RendererPrime {
public:
    enum class State : std::uint8_t { More, Waiting, Done }; // More: call again, there is asking left to do
    RendererPrime(gpu::Context& context, gpu::ShaderLibrary& shaders);
    ~RendererPrime();
    // One part of a renderer's setup, or a look at the compiles. Fails with the compiler's message.
    [[nodiscard]] Result<State> step();

private:
    gpu::Context& context_;
    gpu::ShaderLibrary& shaders_;
    std::unique_ptr<SceneRenderer> renderer_;
    std::shared_ptr<gpu::PipelinePrime> prime_;
    int part_ = 0;
    std::chrono::steady_clock::time_point waitingSince_{};
};

class SceneRenderer {
public:
    // ADR-3374, for a job stepped by a window's frame loop: the texture upload `render` would make for `scene`, in pieces.
    // The mip chains are built on worker threads into `mips` (made here when it is null or of another state of the scene;
    // keep it to give a second renderer the same chains), then uploaded until `deadline`, at least one texture a call.
    // True when `scene`'s textures are all uploaded, so a `render` of it uploads none. `scene`'s textures must not change
    // while `mips` is being built.
    [[nodiscard]] bool prepareTextures(const scene::Scene& scene, std::shared_ptr<SceneMips>& mips,
                                       std::chrono::steady_clock::time_point deadline);

    // ADR-3452: what the first `render` of `scene` would do before drawing that can be done ahead of it, a piece at a
    // time on the window's thread: the texture upload (the same chains, the same bytes) and the cloud noise. Safe over
    // a scene that changes or goes away between calls: the workers read copies, and a changed scene starts again. Works
    // for about until `deadline`, at least one piece a call. `waiting` (a viewport is on screen without the world): it
    // waits for its workers inside the budget and does not wait for an encode. Otherwise it never waits, and a texture
    // that can be compressed is uploaded only compressed. True when nothing is left.
    [[nodiscard]] bool prepareWorld(const scene::Scene& scene, std::shared_ptr<WorldPrep>& prep,
                                    std::chrono::steady_clock::time_point deadline, bool waiting = false);
    // Swaps in whatever the compressor finished since the last call (one atomic read when nothing did), stopping at
    // `deadline`; the rest is swapped by a later call. Every draw does this; a window with no viewport calls it itself.
    void pollCompressedTextures(std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt);
    // True when a `render` of `scene` would upload no texture.
    [[nodiscard]] bool worldPrepared(const scene::Scene& scene) const { return texturesUploaded(scene); }
    [[nodiscard]] static WorldPrepStats worldPrepStats(const WorldPrep& prep);

    SceneRenderer(gpu::Context& context, gpu::ShaderLibrary& shaders);
    ~SceneRenderer();

    [[nodiscard]] Result<void> init();
    // The capture-freeze fix: `init()` a part at a time, parts 0 .. kInitParts - 1 in order (the last one finishes it),
    // so a render job stepped in a window's frame loop spends a fraction of it per step. The renderer is the one
    // `init()` makes.
    static constexpr int kInitParts = 4;
    [[nodiscard]] Result<void> initPart(int part);
    // `initPart` for a renderer that only asks for its pipelines and is thrown away (RendererPrime): call inside a
    // `gpu::PipelinePrimeScope`. The renderer cannot draw.
    [[nodiscard]] Result<void> primePart(int part) { return initPartImpl(part); }
    // (Re)creates the HDR target. Idempotent for equal sizes.
    [[nodiscard]] Result<void> resize(std::uint32_t width, std::uint32_t height);
    // Invalidates camera/model/AO temporal state after an in-place scene reload.
    // The next frame is treated as a new temporal sequence rather than as motion from the old one.
    // (A camera cut needs no call: the scene says so through `Scene::camera.cutSerial`, and
    // `render` takes the screen reset below for it, ADR-912.)
    // This is the *seek* reset: it also restarts the particle pools, because a seek moves the
    // world's clock and the pools are the world's state at that clock.
    void resetTemporalHistory();
    // ADR-1931: a fixed-step clock's rate, so the temporal ring's capture stride is anchored to the timeline's frame
    // number rather than to how many frames this renderer has drawn. The offline render job sets it; 0 (the live
    // default) keys the stride to the frame index.
    void setTimelineFrameRate(double fps) { timelineFrameRate_ = fps; }
    // The same invalidation without the particle pools: what a change of render-target extent
    // needs, and nothing more. A resize throws away screen-space history because the buffers
    // holding it were reallocated at a new size; it has no claim on the simulation, whose alive
    // lists, emit carry and trail rings are not indexed by a pixel. Keeping the two apart is what
    // makes a render-scale change a presentation change (§33/§34) rather than a world event, and
    // it fixes the editor defect that every splitter drag emptied the particle field.
    void resetScreenHistory();

    // Encodes the scene and tonemap passes. `target` must match the size passed to resize().
    [[nodiscard]] Result<void> render(wgpu::CommandEncoder& encoder, const scene::Scene& scene,
                                      const FrameTime& time, const gpu::TargetView& target,
                                      const ShaderFrameInputs* shaderInputs = nullptr);

    // A full frame, submitted, with nothing read back. Offline rendering only needs pixels on the
    // frames it writes; reading a 2880x1800 image back every frame is twenty megabytes of
    // synchronous transfer the live path never performs, and it dominated every headless
    // measurement taken before anyone noticed.
    [[nodiscard]] Result<void> renderFrame(const scene::Scene& scene, const FrameTime& time,
                                           std::uint32_t width, std::uint32_t height,
                                           const ShaderFrameInputs* shaderInputs = nullptr);
    // Full frame into a fresh RGBA8 texture, submitted and read back. For tests and offline use.
    [[nodiscard]] Result<gpu::Image8> renderToImage(const scene::Scene& scene, const FrameTime& time,
                                                    std::uint32_t width, std::uint32_t height,
                                                    const ShaderFrameInputs* shaderInputs = nullptr);
    // Full frame, then the scene-linear HDR image the tonemap pass read (RGBA16F after the post
    // chain, before tone mapping), submitted and read back as floats. For EXR output and tests.
    [[nodiscard]] Result<gpu::ImageF> renderToImageFloat(const scene::Scene& scene, const FrameTime& time,
                                                         std::uint32_t width, std::uint32_t height,
                                                         const ShaderFrameInputs* shaderInputs = nullptr);
    // The RGBA16F texture the tonemap pass sampled in the last render() (the HDR target or the
    // last post output; CopySrc usage), for asynchronous HDR readback. Null before the first frame.
    [[nodiscard]] const wgpu::Texture& hdrOutputTexture() const { return hdrOutput_; }
    // ADR-1879: the scene radiance before the post chain (what a portal view composites into another frame).
    [[nodiscard]] const wgpu::Texture& sceneHdrTexture() const { return hdr_.colorTexture(); }
    // ADR-918: the fog's view of the sky -- the sky's radiance by direction, low-passed, rebuilt
    // on every frame whose fog takes its colour from the sky (`stats().fogSkyMap`). RGBA16F,
    // `kFogSkyWidth` x `kFogSkyHeight`, u = azimuth as the sky's equirect has it, v = the square
    // root of the elevation's sine over the upper hemisphere. For tests and diagnostics.
    static constexpr std::uint32_t kFogSkyWidth = 128;
    static constexpr std::uint32_t kFogSkyHeight = 32;
    [[nodiscard]] const wgpu::Texture& fogSkyMapTexture() const { return fogSkyMap_.texture; }

    // Hot reload of the engine's own WGSL files: rebuilds every pipeline whose shader compiles,
    // keeps the previous pipeline for any that fails, and returns the first error.
    [[nodiscard]] Result<void> reloadEngineShaders();
    [[nodiscard]] std::uint32_t engineShaderReloads() const { return engineReloads_; }
    [[nodiscard]] ShaderStack& shaderStack() { return *shaderStack_; }
    [[nodiscard]] ParticleRenderer& particles() { return *particles_; }
    // ADR-703: the camera-facing strips (Trail), and what they drew last frame.
    [[nodiscard]] const RibbonRenderer& ribbons() const { return *ribbons_; }
    [[nodiscard]] const MeshWireRenderer& meshWire() const { return *meshWire_; }
    [[nodiscard]] const ContactMap& contactMap() const { return *contactMap_; }
    [[nodiscard]] const EcosystemRenderer& ecosystem() const { return *ecosystem_; } // ADR-1200
    // ADR-1200: the Environment seam. Every specialised environment renderer, in the order they run (after the lit
    // pass, before the medium).
    [[nodiscard]] const std::vector<EnvironmentRenderer*>& environments() const { return environments_; }
    [[nodiscard]] AstralRenderer& astral() { return *astral_; } // ADR-1221
    [[nodiscard]] const ShellRenderer& shells() const { return *shells_; }
    // ADR-360's bounded, opt-in particle warm-up, in frames (capped at
    // ParticleRenderer::kMaxWarmUpFrames). 0 -- the default -- keeps the seek behaviour this
    // renderer has always had: pools are emptied and the field refills over one lifetime. Set it
    // on an offline render so the head of a range is not required to accept that bloom.
    void setParticleWarmUpFrames(std::uint32_t frames) { particleWarmUpFrames_ = frames; }
    [[nodiscard]] std::uint32_t particleWarmUpFrames() const { return particleWarmUpFrames_; }
    [[nodiscard]] ProceduralRenderer& procedurals() { return *procedurals_; }
    [[nodiscard]] SdfRenderer& sdfs() { return *sdfs_; } // ADR-027
    [[nodiscard]] VolumeRenderer& volumes() { return *volumes_; } // ADR-032
    [[nodiscard]] Simulation& simulation() { return *simulation_; } // ADR-032
    [[nodiscard]] FieldUniforms& fields() { return *fields_; } // the per-frame field block (ADR-025)
    [[nodiscard]] MaterialPrograms& materialPrograms() { return *materialPrograms_; } // ADR-030
    [[nodiscard]] SplineBuffers& splines() { return *splines_; } // the spline tables (ADR-026)
    [[nodiscard]] PostProcessor& post() { return *postProcessor_; }
    [[nodiscard]] CloudRenderer& clouds() { return *clouds_; } // ADR-2131: for the banded-march test
    [[nodiscard]] gpu::TransientPool& transientPool() { return *pool_; }

    // Installs image-based lighting (normally driven automatically from scene.environment).
    void setIbl(const IblResources& ibl);
    [[nodiscard]] EnvironmentProcessor& environment() { return *environment_; }
    [[nodiscard]] const IblResources& ibl() const { return ibl_; }

    [[nodiscard]] const RenderStats& stats() const { return stats_; }

    // Developer-only snapshot of the last frame's scene-side object and camera state. The
    // renderer owns the snapshot and replaces it at the next frame boundary; callers must not
    // retain references into it across renders.
    void setDiagnosticEntity(std::string name) { diagnosticEntity_ = std::move(name); }
    [[nodiscard]] const std::string& diagnosticEntity() const { return diagnosticEntity_; }
    // ADR-1081: whether the per-object records (`diagnosticFrame().objects`) are built when nothing
    // has named a diagnostic entity. On by default, so a test, a probe or a tool that reads the
    // records off a renderer it made gets them exactly as before. The live editor turns it off: the
    // records cost 1.5 ms of a Glowmere frame (two posed-bounds evaluations per skinned entity, a
    // name copy and a material hash, for every entity) and their only live readers are the selected
    // entity's panel and its trail, which name the entity -- and a named entity turns the records
    // back on for that frame whatever this says. The frame-level fields (camera, matrices, planes,
    // viewport) are always filled; they are a few dozen bytes and the aux debug view reads them.
    void setDiagnosticRecords(bool on) { diagnosticRecords_ = on; }
    [[nodiscard]] bool diagnosticRecords() const { return diagnosticRecords_; }
    // True when the last render built the per-object records.
    [[nodiscard]] bool diagnosticRecordsBuilt() const { return diagnosticRecordsBuilt_; }
    [[nodiscard]] const RendererDiagnosticFrame& diagnosticFrame() const { return diagnosticFrame_; }
    [[nodiscard]] const RenderObjectDiagnostic* diagnosticObject(std::string_view name) const;

    // ---- lighting and quality (ADR-033/034/035) ----
    // Sample counts, resolutions and history lengths only; the scene and its determinism are the
    // same at every tier. Takes effect on the next render().
    void setQuality(QualityTier tier);
    [[nodiscard]] QualityTier quality() const { return tier_; }
    // The settings the caller asked for (the tier, its arms, the live ladder). In the Draft view (ADR-2200) the frame
    // draws with `effectiveQualitySettings()`, which is these with the Draft ceilings applied; in Full the two are equal.
    [[nodiscard]] const QualitySettings& qualitySettings() const { return requestedQuality_; }
    [[nodiscard]] const QualitySettings& effectiveQualitySettings() const { return qualitySettings_; }
    // Overrides individual counts without changing the named tier (tests and benchmarks).
    // Out of line because `renderScale` is consumed by `resize()` and by nothing else, so a caller
    // that changes it on a renderer whose targets already exist has to be re-sized or the change is
    // a silent no-op. ADR-212 hit exactly that and fixed it at one call site by ordering the two
    // statements; the benchmark harness sets a quality arm per block, *after* the targets are
    // sized, so the ordering fix did not reach it. Resolving it here makes the setter mean what it
    // says for every caller, which is also what the adaptive render scale needs.
    void setQualitySettings(const QualitySettings& settings);

    // ---- compressed textures (ADR-3124) ----
    // Takes effect at the next render. Turning it off re-uploads every texture as RGBA8.
    void setTextureCompression(const TextureCompressionSettings& settings);
    [[nodiscard]] const TextureCompressionSettings& textureCompression() const { return compressionSettings_; }
    [[nodiscard]] TextureCompressionStats textureCompressionStats() const;
    // Blocks until the compressor has nothing queued (deferred jobs excepted); the next render swaps the results in.
    // For tests and measurements; the interactive path never waits.
    void waitForTextureCompression();

    // ---- the Draft view (ADR-2200) ----
    // A third axis beside the tier and the live ladder: Full (the default, everywhere) or Draft, in which each heavy
    // feature draws its declared treatment (draft.hpp). Takes effect on the next render(). Returns the overrides it
    // ignored (an unknown feature, or a treatment that feature does not implement), for the caller to report.
    std::vector<std::string> setDraft(const DraftRequest& request);
    [[nodiscard]] const DraftRequest& draft() const { return draft_; }
    [[nodiscard]] ViewMode viewMode() const { return draft_.mode; }
    // Every heavy feature's declaration: the environments (in run order), then volume, shadows, motion blur and DoF,
    // and the skinned crowd.
    [[nodiscard]] std::vector<DraftDeclaration> draftDeclarations() const;
    // The treatment in force for one feature id (Full for an unknown id, and always in Full).
    [[nodiscard]] DraftTreatment draftTreatment(std::string_view feature) const;
    // The state report a badge reads: the features `scene` uses whose treatment is not Full. Empty in Full.
    [[nodiscard]] std::vector<DraftFeatureState> draftState(const scene::Scene& scene) const;
    // The Layers panel's list: the ids of the declared features `scene` actually has (in any view).
    [[nodiscard]] std::vector<std::string> draftPresent(const scene::Scene& scene) const;
    // The layers hidden to see the scene (the request's `hidden`, those the declarations implement).
    [[nodiscard]] std::vector<std::string> hiddenLayers() const;
    // The three layers the engine hides by not drawing them (nothing they simulate changes).
    [[nodiscard]] static constexpr DraftDeclaration particlesDraftDeclaration() {
        return {"particles", "Particles", DraftTreatment::Full, "",
                static_cast<std::uint8_t>(draftBit(DraftTreatment::Full) | draftBit(DraftTreatment::Hidden))};
    }
    [[nodiscard]] static constexpr DraftDeclaration waterDraftDeclaration() {
        return {"water", "Water", DraftTreatment::Full, "",
                static_cast<std::uint8_t>(draftBit(DraftTreatment::Full) | draftBit(DraftTreatment::Hidden))};
    }
    // ADR-3150: height maps (a model's parallax, a terrain's relief) march fewer steps in Draft and do not shadow their
    // own grooves. The rock-into-ground height blend is the material's and is drawn either way.
    [[nodiscard]] static constexpr DraftDeclaration heightMapsDraftDeclaration() {
        return {"heightMaps", "Height maps", DraftTreatment::Reduced, "",
                static_cast<std::uint8_t>(draftBit(DraftTreatment::Full) | draftBit(DraftTreatment::Reduced))};
    }
    [[nodiscard]] static constexpr DraftDeclaration atmosphericsDraftDeclaration() {
        return {"atmospherics", "Sky effects", DraftTreatment::Full, "",
                static_cast<std::uint8_t>(draftBit(DraftTreatment::Full) | draftBit(DraftTreatment::Hidden))};
    }

    // A/B switches for attributing cost. The only trustworthy way to know what a phase costs is
    // to run the frame without it and diff the medians, so the phases the frame timeline reports
    // separately can each be switched off without editing a scene. `--disable` on the command
    // line drives this and logs what it turned off, so an A/B whose two arms are accidentally
    // identical is visible in the run's own output instead of reading as a null result.
    struct PassToggles {
        bool shadows = true; // the depth-only cascade / spot passes
        bool ao = true;      // GTAO + its temporal resolve
        bool volume = true;  // the volumetric march + composite
        bool post = true;    // the built-in post chain (bloom, DoF, grading)
        // ADR-087. Off means the lit pass computes the directional shadow term per pixel, which
        // is what it did before the mask pass existed, so this is the A/B arm for it.
        bool shadowMask = true;

        // ---- forensic isolation (renderer-forensics Phase 4.2) ----------------------------------
        //
        // Each of these removes one subsystem from the frame so a symptom can be attributed to it or
        // cleared of it. They are deliberately *arms of an A/B*, not quality settings: a frame with
        // one of them off is not a frame anybody should ship, and the plan's rule is that every
        // control here isolates a real path rather than merely existing.
        //
        // The list is short on purpose. "Disable terrain" is absent because the renderer cannot
        // honestly answer it: a terrain chunk arrives as an ordinary lit entity with no flag saying
        // where it came from, and a name-prefix guess would be a control that lies at the first
        // scene that names something `chunk`.
        // ADR-207. Off: the frame block reports zero surface waves, so the per-fragment loop
        // returns on its first compare. The arm for "what does the system cost when it is idle".
        bool waves = true;
        // ADR-230. Off: the atmospheric sky layer is not drawn at all -- not a uniform branch, the
        // whole draw is skipped. The arm §12 asks for: "Glowmere + effects disabled" measured
        // against "Glowmere baseline" is vacuous unless the two really differ in what runs.
        bool atmospherics = true;
        // ADR-390. Off: the Cosmic Ocean's draw is not recorded and its uniform is not uploaded.
        // ADR-187. Off: the FXAA output stage does not run, whatever `post/output/antialias` says.
        // Its own arm rather than part of `post`, because the whole-post arm removes the tone map
        // too -- the frame's transfer function moves with it and every threshold in a measurement
        // moves along, which is how the first flicker inventory attributed a stage it had not
        // isolated. This one removes exactly one filter.
        bool antialias = true;
        bool culling = true;      // off: draw everything, whatever the camera cull decided
        bool water = true;        // off: no water surfaces
        bool transparency = true; // off: no blended entities
        bool particles = true;    // off: no particle simulation or draw
        bool animation = true;    // off: skinned meshes draw in bind pose
        // Off: hold the view and projection of the frame the freeze began, while everything else
        // goes on moving. The one control that separates "the object moved" from "the camera moved"
        // without touching the scene at all.
        bool cameraMotion = true;
        // Off: every skinned character holds the pose it had when the arm was set, while the rest of
        // the frame goes on. Deliberately *not* the same control as `animation`, which draws the
        // bind pose: "stop the character moving" and "take the character's pose away" are different
        // questions, and a scene where only one of them changes the picture says which.
        bool animationMotion = true;
        // ADR-119, a probe rather than a setting: off means the scene pass's four *auxiliary*
        // colour targets are not written back out of tile memory at all (StoreOp::Discard). The
        // fragment shader still computes and writes them, so this measures exactly one thing --
        // the cost of storing 24 bytes a pixel to system memory -- and nothing else. The frame it
        // produces is wrong wherever post reads one of them, which is what makes it an arm and not
        // a quality setting.
        bool auxTargetStores = true;
        // ADR-1344. Off: the ecosystem dispatches every host, as before its CPU host cull. The picture is the same
        // bytes either way (test_ecosystem_gpu.cpp), so this arm measures the cull and nothing else.
        bool ecosystemHostCull = true;
    };

    // The arms by name, in one place (renderer forensics Phase 8.3). The CLI's `--disable <list>`,
    // the panel and the automatic bisection all read this table rather than each keeping a private
    // if-chain -- three enumerations of the same set is how an arm ends up reachable from one of
    // them and not the others, and a bisection that cannot see an arm silently clears the subsystem
    // behind it.
    struct PassArm {
        const char* name;
        bool PassToggles::*flag;
    };
    [[nodiscard]] static std::span<const PassArm> passArms();
    // Sets one arm by name. False when the name is not one of `passArms()`.
    [[nodiscard]] static bool setPassArm(PassToggles& toggles, std::string_view name, bool on);
    // Every arm's name, comma separated -- for a message telling somebody what they may write.
    [[nodiscard]] static std::string passArmNames();

    // ---- quality arms (ADR-117) -------------------------------------------------------------
    //
    // A *quality* arm is an A/B arm that changes `QualitySettings` rather than removing a pass.
    // It exists because the two most decision-relevant questions in Phase B cannot be asked with
    // a pass toggle: ADR-112's shortened shadow range is a *setting* (`shadowTexelTarget`, zero
    // restores the pre-ADR-112 rule), and so are the contact march, PCSS and the mask's
    // resolution. Before this, settling any of them meant a rebuild between the arms, which is
    // exactly the block-not-interleaved evidence ADR-112 had to flag as weak about itself.
    //
    // The distinction from a `PassArm` is deliberate and is not cosmetic: a pass arm removes work
    // the frame asked for and produces a frame nobody should ship, while a quality arm selects a
    // configuration that is, by construction, shippable -- every one of these is a value the tier
    // table already sets somewhere. So a quality arm may also be read as "what would this tier
    // choice cost", which a pass toggle may not.
    struct QualityArm {
        const char* name;
        void (*apply)(QualitySettings&);
        const char* what; // what the arm does, for the log line that records the conditions
    };
    [[nodiscard]] static std::span<const QualityArm> qualityArms();
    // Applies one arm by name to `settings`. False when the name is not one of `qualityArms()`.
    [[nodiscard]] static bool setQualityArm(QualitySettings& settings, std::string_view name);
    // Every quality arm's name, comma separated.
    [[nodiscard]] static std::string qualityArmNames();
    // What an arm does, or an empty view when the name is not an arm.
    [[nodiscard]] static std::string_view qualityArmDescription(std::string_view name);

    // ADR-114: compute the froxel grid's occupancy on the CPU each frame. Off by default. It is
    // `kClusterCount * localLights` sphere-against-box tests on the submitting thread, so it
    // belongs to a diagnostic run and not to a timing one; `RenderStats::haveClusters` records
    // which kind of run a number came from.
    void setClusterStatsEnabled(bool on) { clusterStats_ = on; }
    // ADR-2515: the Draft city's lights -- froxel lists in rank order and the Draft city's procedurals at the
    // ReducedLights tier -- whenever the Draft city is on (`QualitySettings::cityDraft`, live only). On by default;
    // false (or `AVGEN_DRAFT_CITY_LIGHTS_OFF`) leaves the Draft city lit as ADR-2421 left it, for A/B timing.
    void setDraftCityLights(bool on) { draftCityLights_ = on; }
    [[nodiscard]] bool clusterStatsEnabled() const { return clusterStats_; }

    void setPassToggles(const PassToggles& toggles);
    [[nodiscard]] const PassToggles& passToggles() const { return toggles_; }
    [[nodiscard]] ShadowRenderer& shadows() { return *shadows_; }     // ADR-034
    [[nodiscard]] SkinningRenderer& skinning() { return *skinning_; } // ADR-086
    [[nodiscard]] AoRenderer& ambientOcclusion() { return *ao_; }     // ADR-034
    [[nodiscard]] ShadowMaskRenderer& shadowMask() { return *shadowMask_; } // ADR-087
    [[nodiscard]] ShadowMaskRenderer& closeCasters() { return *closeCasters_; } // ADR-3376
    // Displays one auxiliary target full-screen instead of the shaded frame (ADR-035).
    void setAuxDebugView(AuxDebugView view) { auxDebugView_ = view; }
    // ADR-1492: the live editor's renderer computes the velocity target only when something reads it this frame --
    // motion blur open on the live level, or an aux debug view. Otherwise procedural draws skip the previous-frame
    // deformer chain (a quarter of their vertex work) and write zero motion. Off (the default) for every other
    // renderer: an offline render, a render job's AOVs and the tests read the target whatever post does.
    void setVelocityOnDemand(bool on) { velocityOnDemand_ = on; }
    // ADR-1493 / ADR-1812: material programs compiled to straight-line WGSL in every lit path that runs them -- the
    // procedural pass, entity meshes, skinned meshes and SDF surfaces. Async in the live editor and the live profile
    // (the interpreter draws until a variant lands); Blocking in offline renders (each frame waits for its variant,
    // so a render never switches mid-sequence); Off (the default) everywhere else, the tests included.
    void setCompiledMaterials(CompiledMaterialsMode mode);
    [[nodiscard]] CompiledMaterialsMode compiledMaterialsMode() const { return compiledMode_; }
    // Variants still building, over every lit path (0 when none was asked for).
    [[nodiscard]] std::size_t compiledMaterialsPending() const;
    // True when every lit path that has a variant for this frame's programs is drawing it (ADR-1493's
    // `compiledMaterialsActive`, over all paths).
    [[nodiscard]] bool compiledMaterialsActive() const;
    [[nodiscard]] bool velocityOnDemand() const { return velocityOnDemand_; }
    // True when the last frame's velocity target was left unwritten (zero motion), for the tests and the profile.
    [[nodiscard]] bool velocitySkipped() const { return velocitySkipped_; }
    [[nodiscard]] AuxDebugView auxDebugView() const { return auxDebugView_; }
    // How hard the view's own ramp is driven; zero means the view's default. It exists because a
    // far plane is not a scene: RendererQA's camera sees three kilometres and its geometry is
    // thirty metres away, so a linear depth ramped over the far plane puts every surface in the
    // scene inside one of 256 steps. The knob says "show me the first N metres" without the view
    // having to lie about what it is showing -- the displayed value stays proportional to distance,
    // and the constant it is proportional to is in the uniform rather than in somebody's head.
    void setAuxDebugScale(float scale) { auxDebugScale_ = scale; }
    [[nodiscard]] float auxDebugScale() const { return auxDebugScale_; }
    // The auxiliary targets of the last frame (debug tools and tests).
    [[nodiscard]] const wgpu::TextureView& normalRoughnessView() const { return normalRough_.view; }
    [[nodiscard]] const wgpu::TextureView& velocityView() const { return velocity_.view; }
    [[nodiscard]] const wgpu::TextureView& emissionView() const { return emission_.view; }
    [[nodiscard]] const wgpu::TextureView& identifierView() const { return ids_.view; }
    [[nodiscard]] const wgpu::TextureView& linearDepthView() const { return linearDepth_.view; }
    // ADR-1820: whether the last frame drew glossy screen-space reflections (the optimizer offers the lever then).
    [[nodiscard]] bool glossySsrDrawn() const { return glossySsrDrawn_; }
    [[nodiscard]] const wgpu::Texture& normalRoughnessTexture() const { return normalRough_.texture; }
    [[nodiscard]] const wgpu::Texture& velocityTexture() const { return velocity_.texture; }
    [[nodiscard]] const wgpu::Texture& emissionTexture() const { return emission_.texture; }
    [[nodiscard]] const wgpu::Texture& identifierTexture() const { return ids_.texture; }
    [[nodiscard]] const wgpu::Texture& linearDepthTexture() const { return linearDepth_.texture; }
    // ADR-255: the shadow AOV's source. Unlike the five above this target is NOT written every
    // frame -- it exists only when something asked for it, which for an export is
    // `shadowMask().setExportRequested(true)`. `shadowMask().encoded()` is the question to ask
    // before reading it; a texture read when no pass ran is the 1x1 white stand-in, and a constant
    // that looks like a render is the failure ADR-242 and ADR-255 are both about.
    [[nodiscard]] const wgpu::Texture& shadowTexture() const { return shadowMask_->exportTexture(); }
    // The packed lights and the froxel grid of the last frame (tests and tools). The cluster buffer
    // holds `kClusterCount` counts followed by `kMaxLightsPerCluster` indices per cluster.
    [[nodiscard]] const wgpu::Buffer& lightBuffer() const { return lightBuffer_; }
    [[nodiscard]] const wgpu::Buffer& clusterBuffer() const { return clusterBuffer_; }
    // The overdraw counter (ADR-115): one u32 per pixel of the render target, valid after a frame
    // rendered with AuxDebugView::Overdraw or ::FragmentDensity selected (tools and tests).
    [[nodiscard]] const wgpu::Buffer& overdrawBuffer() const { return overdrawBuffer_; }

    // The 2D composition (ADR-083). The one hook the renderer offers whatever draws over the
    // finished picture: it is called after the tone map has written `target` and before the frame
    // timeline is resolved, and the renderer knows nothing else about it. Null by default, so a
    // frame with no composition is encoded exactly as it was before.
    void setOverlay(FrameOverlay* overlay) { overlay_ = overlay; }
    [[nodiscard]] FrameOverlay* overlay() const { return overlay_; }

    // Debug drawing (ADR-031): the host fills this before render() and the geometry is drawn over
    // the lit scene. Empty by default, so a frame with no debug geometry is encoded as before.
    [[nodiscard]] DebugDraw& debugDraw() { return *debug_; }
    void setDebugDepthTest(bool on) { debugDepthTest_ = on; }

    // ---- traced-opaque mode (ADR-2254, ADR-2255) --------------------------------------------------------------------
    //
    // A hybrid job hands the renderer a path-traced frame for the NEXT render(): its opaque surfaces replace the
    // raster's (the opaque, procedural and SDF draws, in the depth prepass and the scene pass, and the glossy SSR's
    // re-draw of them), and everything else the frame draws -- shadow maps, sky, atmosphere, portal, water, blended
    // entities, refraction, wire, particles, ribbons, shells, the Environment seam, the volume composite, distortion,
    // post -- runs as it always does, over it. One-shot: the render that consumes it clears it, so no later frame can
    // draw a stale trace. Never set: every frame is encoded exactly as before (the md5 gate holds that).
    //
    // Offline only. A renderer is an offline deliverable's when its host says so (app::RenderJob does); any other
    // renderer -- the live view, a show, the editor -- refuses a traced frame with the reason, and is never silently
    // given one (ADR-2255). A renderer in the Draft view refuses as well, with its reason (ADR-2340).
    //
    // ADR-2218: it also makes the frame's ambient occlusion stateless, whatever the tier -- no history, a fixed
    // pattern and a spatial resolve -- so an offline frame depends on that frame alone (a seek, a play, a range and
    // a full render deliver the same picture). A renderer that is not a deliverable's keeps its AO history.
    void setOfflineDeliverable(bool on) { offlineDeliverable_ = on; }
    // ADR-2445: submit the frame as several command buffers, split at its heavy passes, so no one buffer runs past the
    // OS's GPU watchdog (Neon Dreams offline: 400-540 ms of GPU in one buffer, and a loaded GPU stretched it to the
    // limit). Queue order is submission order, so the picture is the same. ADR-3274: and any single pass predicted to run
    // long is drawn in bands (gpu/work_slicer.hpp), whatever the size.
    void setSplitSubmissions(bool on);
    // ADR-3064: the live editor's split (ADR-3060) times its cloud march without stalling a cheap frame. ADR-3274: and
    // its other passes are cut only when they would hold the display up.
    void setLiveMarchTiming(bool on);
    [[nodiscard]] gpu::WorkSlicer& slicer() { return *slicer_; }
    // ADR-3386: what the renderer cannot see for itself, given before each of the window's frames.
    struct WorkContext {
        std::uint64_t edits = 0;   // the project's authored revision
        bool show = false;         // people are watching: only an edit has a pass measured again
        bool besideRender = false; // a render of this process has the GPU too
    };
    void setWorkContext(const WorkContext& context) { workContext_ = context; }
    // ADR-3274: why the frame just encoded stopped part way, or empty. Its picture is incomplete and must not be used.
    [[nodiscard]] const std::string& stoppedWork() const;
    [[nodiscard]] bool stoppedTooHeavy() const; // a pass could not be made small enough (the GPU is fine)
    [[nodiscard]] std::uint32_t frameSubmissions() const { return frameSubmissions_; } // the fixed splits; slicer().stats() has the rest
    // ADR-2235 (sim-only pre-roll): `render` runs only what feeds the particle compute -- the field block (fields and the
    // audio ring), the spline table, the ADR-032 grid simulation's step, the particle frame context and the particle
    // emit / simulate / compact / glow passes -- and returns before the depth prepass, any raster, the clouds, the
    // volumes, post and the portal view. A render job's particle-only pre-roll frames; nothing is drawn.
    // ADR-3441: off while this renderer draws a frame whose missing cloud history is not the film's own (the first
    // drawn frame of a mid-film pre-roll, a warm-up): that frame marches once, as before.
    void setHistoryConvergence(bool on) { historyConvergence_ = on; }
    void setSimulateOnly(bool on) { simulateOnly_ = on; }
    [[nodiscard]] bool simulateOnly() const { return simulateOnly_; }
    [[nodiscard]] bool offlineDeliverable() const { return offlineDeliverable_; }
    // Why this renderer cannot take a traced frame now, or empty when it can.
    [[nodiscard]] std::string tracedOpaqueRefusal() const;
    // Refused (with the reason) when `tracedOpaqueRefusal` says so, or when the frame is not the HDR target's size.
    [[nodiscard]] Result<void> setTracedFrame(std::shared_ptr<const TracedFrame> frame);
    [[nodiscard]] bool tracedFramePending() const { return traced_ != nullptr; }

    // ADR-233. Above this cost, a procedural-sky IBL rebuild waits for the slider driving it to
    // stop moving rather than taking the frame away on every frame of the drag -- the same policy,
    // and the same pure function, ADR-084 gave procedural geometry.
    //
    // **Zero -- the default -- means rebuild whenever the sky's hash moves**, which is the
    // behaviour an offline render requires and gets: the deferral reads a wall clock, and a wall
    // clock has no business deciding what a deterministic render contains. Only the live editor
    // sets it, in `Application::runLive`.
    void setInteractiveEnvironmentBudget(double budgetMs) { interactiveEnvBudgetMs_ = budgetMs; }
    // ADR-1805: live editor only, like the budget above: pipelines first needed mid-performance compile in the
    // background and their surfaces draw a fallback until they land (ProceduralRenderer::setDeferredPipelines).
    // Off by default and in every offline render.
    void setInteractivePipelineDeferral(bool on);
    // The on-demand pipelines a frame under that deferral started that are still compiling (zero when none were).
    [[nodiscard]] std::size_t onDemandPipelinesPending() const;
    // Renders only (never the live window): lit features in the mask from the first frame (foreseenLitFeatures).
    void setForeseenLitFeatures(std::uint32_t mask) { foreseenLit_ = mask; }
    // Starts the on-demand pipelines `scene` could need at any time, in its first frame or not (glass, glossy
    // reflections, unlit and refractive surfaces), with the lit features seen so far. Under the deferral above: a render
    // job's warm-up, after its first frame, so that its own renderer finds them built.
    void prepareOnDemandPipelines(const scene::Scene& scene);
    // Keeps the finished ones alive on the device past this renderer, for the next renderer's identical request.
    void retainOnDemandPipelines();
    // ADR-1070, live only. A sky whose colours a performance routes (a chord painting the dusk)
    // moves on every frame, and each move past ADR-1022's tolerance used to cost the whole blocking
    // IBL chain inside a frame -- 7-17 ms, several times a second, each one a dropped frame. With
    // this on, the BACKGROUND draws the sky from the frame's own values (exact, every frame), and
    // the LIGHTING cube is rebuilt at most `maxRateHz` times a second, its passes spread across
    // frames (`passBudget` texel-samples a frame) and swapped in when the last is submitted. The
    // lighting lags the sky by at most about 1 / maxRateHz plus the frames the build is spread over.
    //
    // Off by default and off in every offline render: the schedule reads a wall clock. Offline the
    // cube is rebuilt whenever the hash moves and the background reads it, as before.
    struct LiveSkyLighting {
        bool enabled = false;
        double maxRateHz = 2.0;   // lighting rebuilds a second, at most
        double passBudget = 4.0e6; // texel-samples of the chain a frame (the whole chain is about 19e6)
    };
    void setLiveSkyLighting(const LiveSkyLighting& live) { liveSky_ = live; }
    [[nodiscard]] const LiveSkyLighting& liveSkyLighting() const { return liveSky_; }
    // ADR-1070: lighting builds completed through the live schedule, and whether one is in flight.
    [[nodiscard]] std::uint64_t liveSkyBuilds() const { return liveSkyBuilds_; }
    [[nodiscard]] bool liveSkyBuildInFlight() const;
    // True while the sky on screen is behind the sky the parameters ask for. The canvas says so;
    // a picture that is deliberately a few frames stale must never be silently stale.
    [[nodiscard]] bool environmentAwaitingRebuild() const { return skyDeferral_.deferring; }
    // The frame's GPU timestamp timeline (gpu/frame_timeline.hpp). Every pass marks itself on it;
    // `passes()` is the per-pass breakdown of the last completed frame, in submission order.
    [[nodiscard]] gpu::FrameTimeline& timeline() { return *timeline_; }
    // Pumps the timeline and fans the per-pass numbers out into stats(). Call after Submit();
    // never blocks. renderFrame()/renderToImage() do it for you.
    void collectFrameTimings();
    [[nodiscard]] const gpu::RenderTarget& hdrTarget() const { return hdr_; }
    // DF (Effect Library Wave 1): what the distortion passes did on the last frame -- whether the
    // gate held (`encoded` false), how many proxies, the rects, and the two passes' GPU times.
    [[nodiscard]] const DistortionStats& distortionStats() const { return distortion_->stats(); }
    [[nodiscard]] bool initialised() const { return initialised_; }

    // ADR-128: the object slot buffer grows to fit the frame rather than being a 256-slot ceiling.
    // `kInitialObjects` is only what init() allocates so a small scene pays what it used to;
    // `ensureObjectCapacity` raises it before the entity loop runs, and `objectCapacity()` reports
    // what the frame actually has. The one number that is still a limit is the byte budget below.
    static constexpr std::uint32_t kInitialObjects = 256;
    // ADR-1143: 768 (dynamic-offset alignment 256 x 3) since ObjectUniforms passed 512 bytes.
    static constexpr std::uint32_t kObjectStride = 768;
    // The ceiling is a memory budget, not a slot count: 64 MiB of object uniforms. It exists so a
    // scene that asks for a preposterous number of entities fails loudly at a documented number
    // instead of asking the driver for a gigabyte. 131,072 slots is ~470x Glowmere's 278 entities,
    // and eight times the 16,383 distinct entity indices the pick-id encoding can even name
    // (scene/scene_types.hpp, kPickIndexBits) -- so the identifier target runs out of names long
    // before this runs out of slots, and that is deliberate: this must never be the binding limit.
    // Written as a plain decimal mebibyte count and multiplied up, so the CPU/WGSL layout guards
    // can scrape it the way they scrape every other constant they refuse to retype.
    static constexpr std::uint32_t kObjectBufferBudgetMiB = 64;
    static constexpr std::uint64_t kObjectBufferByteBudget =
        static_cast<std::uint64_t>(kObjectBufferBudgetMiB) * 1024ull * 1024ull;
    static constexpr std::uint32_t kMaxObjectCapacity =
        static_cast<std::uint32_t>(kObjectBufferByteBudget / kObjectStride);
    static_assert(kObjectStride % 256 == 0);
    static_assert(sizeof(ObjectUniforms) <= kObjectStride);
    static_assert(kMaxObjectCapacity >= kInitialObjects);
    // Slots the object buffer currently holds. Not a constant: it is what the last
    // `ensureObjectCapacity` settled on, and tests read it to prove the cap moved.
    [[nodiscard]] std::uint32_t objectCapacity() const { return objectCapacity_; }
    static constexpr wgpu::TextureFormat kHdrFormat = wgpu::TextureFormat::RGBA16Float;
    static constexpr wgpu::TextureFormat kDepthFormat = wgpu::TextureFormat::Depth24Plus;
    // Auxiliary targets (ADR-035). Normal + roughness packs an octahedral normal in rg, the
    // roughness in b and a flag byte in a; identifiers pack the object id in the low 16 bits and
    // the material id in the high 16.
    static constexpr wgpu::TextureFormat kNormalFormat = wgpu::TextureFormat::RGBA16Float;
    static constexpr wgpu::TextureFormat kVelocityFormat = wgpu::TextureFormat::RG16Float;
    static constexpr wgpu::TextureFormat kEmissionFormat = wgpu::TextureFormat::RGBA16Float;
    static constexpr wgpu::TextureFormat kIdFormat = wgpu::TextureFormat::R32Uint;
    static constexpr wgpu::TextureFormat kLinearDepthFormat = wgpu::TextureFormat::R32Float;
    // ADR-1813: the depth prepass's surface normals for GTAO -- rg = octahedral world normal (the interpolated vertex
    // normal, facing the camera), b = the axial view depth it was written at, a = 1 where written.
    static constexpr wgpu::TextureFormat kPrepassNormalFormat = wgpu::TextureFormat::RGBA16Float;
    static constexpr std::uint32_t kAuxTargetCount = 4;

private:
    struct GpuMesh {
        wgpu::Buffer vertices;
        wgpu::Buffer indices;
        // ADR-086: the joint indices and weights, in a second vertex buffer. Null for a static
        // mesh, which is every mesh in every scene that has no character in it.
        wgpu::Buffer skin;
        std::uint32_t indexCount = 0;
        // Where its indices came from: the scene mesh's own, or a level of its LOD chain (ADR-3365).
        int sourceLevel = -1;
    };
    // ADR-3365: the same triangles wound the other way, for a mirrored entity. Built the first time one is drawn and
    // dropped with the meshes, so a scene with nothing mirrored holds none.
    const wgpu::Buffer& mirroredIndices(const scene::Scene& scene, std::uint32_t mesh, const GpuMesh& geometry);
    std::unordered_map<const GpuMesh*, wgpu::Buffer> mirroredIndices_;
    // ADR-351: one mesh's coarser rungs on the GPU, and what the selector needs to cost them.
    // `levels[0]` is LOD1 -- LOD0 is `meshes_[base]` and is never copied, which is what keeps the
    // source mesh the only source mesh. Empty for every mesh with no chain, which is all of them
    // until a scene asks.
    struct GpuMeshLod {
        std::vector<GpuMesh> levels;
        // Rung 0 is the source, so this is one longer than `levels` and is indexed by the level the
        // selector returns. Surface areas are in the mesh's own units; the instance's scale is
        // applied where the record is built.
        std::vector<LodRung> rungs;
        float hysteresis = 0.0f;
        float maxScreenError = -1.0f; // negative takes the policy's calibrated default
    };
    enum class LitVariant : std::uint8_t { OpaqueCull, OpaqueNoCull, Blend };
    // One auxiliary colour target: its texture, its view and nothing else.
    struct AuxTarget {
        wgpu::Texture texture;
        wgpu::TextureView view;
        [[nodiscard]] bool valid() const { return texture != nullptr; }
    };

    // Renders into a fresh RGBA8 texture with CopySrc usage, submits and waits (the sync path).
    [[nodiscard]] Result<void> initPartImpl(int part);
    [[nodiscard]] Result<void> initPart0();
    [[nodiscard]] Result<void> initPart1();
    [[nodiscard]] Result<void> initPart2();
    [[nodiscard]] Result<void> initPart3();
    [[nodiscard]] Result<void> initTail();
    Result<wgpu::Texture> renderSubmitted(const scene::Scene& scene, const FrameTime& time, std::uint32_t width,
                                          std::uint32_t height, const ShaderFrameInputs* shaderInputs);
    Result<void> createPipelines();
    Result<void> createAuxTargets(std::uint32_t width, std::uint32_t height);
    Result<void> createLightResources();
    // ADR-1813: `withNormal` builds the prepass variant that also writes `prepassNormal_` (fs_depth_normal).
    Result<wgpu::RenderPipeline> createDepthOnlyPipeline(const wgpu::ShaderModule& module, bool withNormal = false,
                                                         bool cullBack = false, bool everyFragment = false);
    Result<wgpu::RenderPipeline> createLinearDepthPipeline(const wgpu::ShaderModule& module);
    Result<void> createAuxDebugResources(const wgpu::ShaderModule& module);
    [[nodiscard]] Result<wgpu::RenderPipeline> auxDebugPipelineFor(wgpu::TextureFormat format);
    // ADR-115: the opt-in overdraw / fragment-density counting pass. See overdraw_count.wgsl for why
    // it is a separate pipeline layout (frame + object + its own storage buffer) rather than a
    // variant of the ordinary opaque pipelines.
    Result<void> createOverdrawResources();
    Result<wgpu::RenderPipeline> createOverdrawCountPipeline(const wgpu::ShaderModule& module);
    void rebuildFrameBindGroups();
    // Packs this frame's lights, uploads them and encodes the cluster build.
    void updateLights(wgpu::CommandEncoder& encoder, const scene::Scene& scene, const glm::mat4& view,
                      float aspect, FrameUniforms& frame);
    // ADR-1562: with `startInto`, the compile is started into it (init waits for it) and an empty pipeline returned.
    // ADR-1642: `programTextures` builds the variant that samples material programs' textures (MAT_PROGRAM_TEXTURES).
    // ADR-1812: with `sink`, the finished descriptor is handed to it (a compiled-materials variant starts it) and an
    // empty pipeline returned.
    Result<wgpu::RenderPipeline> createLitPipeline(const wgpu::ShaderModule& module, LitVariant variant,
                                                   wgpu::RenderPipeline* startInto = nullptr,
                                                   bool programTextures = false,
                                                   const CompiledMaterialVariants::Start* sink = nullptr,
                                                   std::uint32_t litFeatures = 0x3FFu, bool refract = false,
                                                   bool ssr = false, // ADR-1820
                                                   const wgpu::PipelineLayout* layout = nullptr); // ADR-3345
    // ADR-1819: the refractive entities' pipelines (fs_main_refract culled and two-sided, and the depth lay-down), built
    // the first time a frame has one. False when they failed (those entities draw opaque).
    bool ensureEntityRefractPipelines(std::uint32_t litFeatures);
    // ADR-1820: the glossy-SSR pipelines (`fs_main_ssr`, additive, colour only), specialised like the refraction's.
    bool ensureEntitySsrPipelines(std::uint32_t litFeatures);
    // ADR-1815: the lit features this frame's entity draws can reach (rendering/lit_features.hpp), from the frame
    // uniforms, the staged object uniforms of `items` and the packed lights. Every feature when the scene has SDF
    // objects (their meshed draws use the entity pipelines with uniforms this scan does not see).
    [[nodiscard]] std::uint32_t litFeaturesInUse(const scene::Scene& scene, const FrameUniforms& frame,
                                                 std::span<const std::pair<std::uint32_t, const scene::Entity*>> items,
                                                 std::uint32_t lightCount) const;
    // ADR-1642: the three textured lit variants, built the first time a frame draws an entity whose program has a
    // texture op (none for a scene without one). False when they failed (those entities draw untextured).
    bool ensureTexturedLitPipelines();
    // ADR-1642: whether `material`'s program (as uploaded this frame) has a texture op.
    [[nodiscard]] bool programSamplesTexture(const scene::Material& material) const;
    // ADR-1642: says once, per surface, that a procedural or SDF surface's program samples a texture it cannot read
    // (only the entity pass has the textured variant).
    void warnUntexturedPaths(const scene::Scene& scene);
    std::unordered_set<std::string> untexturedWarned_;
    Result<wgpu::RenderPipeline> createGridPipeline(const wgpu::ShaderModule& module);
    Result<wgpu::RenderPipeline> createSkyboxPipeline(const wgpu::ShaderModule& module);
    Result<wgpu::RenderPipeline> createAtmospherePipeline(const wgpu::ShaderModule& module);
    Result<wgpu::RenderPipeline> createFogSkyPipeline(const wgpu::ShaderModule& module); // ADR-918
    Result<wgpu::RenderPipeline> tonemapPipelineFor(wgpu::TextureFormat format);
    Result<wgpu::RenderPipeline> finishPipeline(const wgpu::RenderPipelineDescriptor& desc, const char* label);
    void uploadMeshes(const scene::Scene& scene);
    void uploadTextures(const scene::Scene& scene);
    [[nodiscard]] bool texturesUploaded(const scene::Scene& scene) const;
    void beginTextureUpload(const scene::Scene& scene);
    // ADR-3452: what a preparation already worked out for a compressible texture.
    struct PreparedTexture {
        Hash128 key;
        assets::TextureRole role;
        std::shared_ptr<const scene::TextureData> image;
    };
    void uploadNextTexture(const scene::Scene& scene, const std::vector<std::vector<std::uint8_t>>* chain,
                           const PreparedTexture* prepared = nullptr);
    void finishTextureUpload(const scene::Scene& scene);
    // ADR-1642: the material programs' images as one array per colour space, rebuilt when the scene's table changes.
    void uploadProgramTextures(const scene::Scene& scene);
    // ADR-715: uploads the scene's terrain height bake when it is not the one already resident.
    void uploadTerrainHeight(const scene::Scene& scene);
    [[nodiscard]] const wgpu::TextureView& terrainHeightView() const {
        return terrainHeight_.valid() ? terrainHeight_.view : terrainHeightDefault_.view;
    }
    void updateEnvironment(const scene::Scene& scene);
    void updateSpectrum(const analysis::AnalysisFrame* frame);
    void updateWaveform(const audio::WaveformWindow* window);
    Result<void> ensurePostTargets(std::uint32_t width, std::uint32_t height);
    wgpu::BindGroup tonemapBindGroupFor(const wgpu::TextureView& view);
    void ensureTonemapBindGroup();
    void rebuildIblBindGroup();
    // ADR-3345: with `surface`, the same material in the surface shaders' layout, with that shader's two uniforms.
    const wgpu::BindGroup& materialBindGroup(const scene::Material& material,
                                             const SurfaceShaders::Version* surface = nullptr);
    const gpu::GpuTexture& textureOrDefault(const scene::TextureRef& ref, const gpu::GpuTexture& fallback) const;

    gpu::Context& context_;
    gpu::ShaderLibrary& shaders_;
    std::unique_ptr<gpu::FrameTimeline> timeline_;
    WorkContext workContext_;
    bool liveWindow_ = false; // setLiveMarchTiming
    bool historyConvergence_ = true; // ADR-3441
    std::unique_ptr<gpu::WorkSlicer> slicer_; // ADR-3274: cuts the frame's passes; the timeline carries it to them
    // ADR-3274: a pass drawn in bands encodes its draws once per band; only the first band's are counted.
    class DrawCounters {
    public:
        DrawCounters(SceneRenderer& owner, bool first);
        ~DrawCounters();
        DrawCounters(const DrawCounters&) = delete;
        DrawCounters& operator=(const DrawCounters&) = delete;

    private:
        SceneRenderer& owner_;
        std::unique_ptr<RenderStats> frame_;
        std::unique_ptr<ProceduralStats> procedurals_;
        std::uint32_t skinnedDraws_ = 0;
    };
    [[nodiscard]] DrawCounters holdCounters(bool first) { return DrawCounters(*this, first); }
    std::unique_ptr<gpu::SamplerCache> samplers_;
    std::unique_ptr<EnvironmentProcessor> environment_;
    std::unique_ptr<ShaderStack> shaderStack_;
    std::unique_ptr<FieldUniforms> fields_;
    std::unique_ptr<MaterialPrograms> materialPrograms_;
    std::unique_ptr<SplineBuffers> splines_;
    std::unique_ptr<ParticleRenderer> particles_;
    std::uint32_t particleWarmUpFrames_ = 0; // ADR-360, opt-in

    std::unique_ptr<ProceduralRenderer> procedurals_;
    std::unique_ptr<SdfRenderer> sdfs_;
    std::unique_ptr<VolumeRenderer> volumes_;
    std::unique_ptr<VolumetricLightRenderer> volumetricLight_; // ADR-2210
    std::unique_ptr<DebugDraw> debug_;
    FrameOverlay* overlay_ = nullptr;
    bool debugDepthTest_ = true;
    std::unique_ptr<Simulation> simulation_;
    std::unique_ptr<ShadowRenderer> shadows_; // ADR-034
    std::unique_ptr<SkinningRenderer> skinning_; // ADR-086
    // ADR-1812: the entity lit pass's compiled-materials variants (pbr.wgsl): pipelines 0-2 are LitVariant
    // OpaqueCull, OpaqueNoCull, Blend; 3-5 the same with program textures, present only when a program samples one.
    std::unique_ptr<CompiledMaterialVariants> entityMaterials_;
    std::unique_ptr<SurfaceShaders> surfaceShaders_; // ADR-3345
    CompiledMaterialsMode compiledMode_ = CompiledMaterialsMode::Off;
    // ADR-1815: the lit features this scene has used since it opened. Sticky, so a feature that comes and goes with the
    // music (a wave on the beat) costs one more variant once, not a variant switch every time it appears.
    std::uint32_t litFeaturesSeen_ = 0;
    std::uint64_t litFeaturesScene_ = 0;
    std::uint32_t foreseenLit_ = 0; // setForeseenLitFeatures
    std::unique_ptr<AoRenderer> ao_;          // ADR-034
    std::unique_ptr<ShadowMaskRenderer> shadowMask_; // ADR-087
    std::unique_ptr<ShadowMaskRenderer> closeCasters_; // ADR-3376
    std::unique_ptr<WaterRenderer> water_;           // ADR-099
    std::unique_ptr<EcosystemRenderer> ecosystem_;   // ADR-1200: the first Environment, after pass 1
    std::unique_ptr<AstralRenderer> astral_;         // ADR-1221: the Astral Forge, the second Environment
    std::unique_ptr<CloudRenderer> clouds_; // ADR-1289
    std::vector<EnvironmentRenderer*> environments_; // ADR-1200: the seam, in run order (owned by SceneRenderer)
    std::unique_ptr<ContactAnswersRenderer> contactAnswers_; // ADR-3238
    std::unique_ptr<ContactMarksRenderer> contactMarks_;     // ADR-3247
    std::unique_ptr<ContactMap> contactMap_;         // ADR-3235: what bodies press aside, for the plants
    std::unique_ptr<MeshWireRenderer> meshWire_;     // ADR-1862: a mesh entity's triangle edges, pass 1's blended section
    // ADR-1879: a portal view. The destination world is drawn by a renderer of its own (its meshes, shadows, sky and
    // temporal state never churn), into its own target, and composited here. Portals nest (a world seen through a
    // portal may hold one of its own, Gate C: `portalDepth_` caps the chain); once the camera has crossed, the
    // destination's renderer draws the whole frame into this renderer's target and this world is not drawn at all.
    std::unique_ptr<SceneRenderer> portalRenderer_;
    int portalDepth_ = 0;
    static constexpr int kMaxPortalDepth = 3;
    // ADR-1885: one renderer per scene across the journey. The root renderer registers the scene it draws; a portal
    // that leads back to that scene (a return to the root) asks the root renderer to draw it ("plain": without its
    // own portal state) rather than uploading the same world into a second renderer.
    std::shared_ptr<std::unordered_map<const scene::Scene*, SceneRenderer*>> registry_;
    bool plain_ = false;
    bool busy_ = false; // ADR-1885: drawing its own world into the current frame
    bool handingOff_ = false; // handing this frame to the world the camera crossed into (a view back here is skipped)
    SceneRenderer* portalSource_ = nullptr; // whose scene radiance the portal pass reads this frame
    const scene::PostSettings* inheritedPost_ = nullptr;         // a portal view's source's (null: the scene's own)
    const scene::TemporalSettings* inheritedTemporal_ = nullptr;
    std::vector<std::uint8_t> temporalSlots_; // ADR-1934: each entity's gate slot, refreshed per frame
    [[nodiscard]] const scene::PostSettings& postOf(const scene::Scene& scene) const {
        return inheritedPost_ != nullptr ? *inheritedPost_ : scene.post;
    }
    wgpu::Texture portalTarget_;
    wgpu::RenderPipeline portalPipeline_;
    wgpu::BindGroupLayout portalLayout_;
    wgpu::Buffer portalParams_;
    wgpu::Buffer executionStamp_; // ADR-2131: where renderSubmitted's frame copies its execution stamp
    wgpu::Sampler portalSampler_;
    [[nodiscard]] Result<void> ensurePortalPipeline();
    // Draws the destination into the portal target, or, `direct` given (crossed), into that target instead.
    [[nodiscard]] Result<void> encodePortalView(wgpu::CommandEncoder& encoder, const scene::Scene& scene, const FrameTime& time,
                                                std::uint32_t width, std::uint32_t height, const gpu::TargetView* direct = nullptr);
    std::unique_ptr<RibbonRenderer> ribbons_;        // ADR-703 (Wave 1): RIBBON, pass 1's blended section
    std::unique_ptr<ShellRenderer> shells_;          // Wave 3: SHELL, pass 1's blended section
    std::unique_ptr<PostProcessor> postProcessor_;
    // ADR-410. Runs between the scene pass and the post chain: captures the clean scene radiance
    // into a bounded ring and applies whatever temporal effects the scene authored. Reset by
    // `resetTemporalHistory()` along with the AO history and the particle pools -- one hook for
    // every temporal consumer, never a second one.
    std::unique_ptr<TemporalEffects> temporal_;
    double timelineFrameRate_ = 0.0; // ADR-1931
    std::unique_ptr<DistortionRenderer> distortion_; // DF: after the volume composite, before post
    std::unique_ptr<gpu::TransientPool> pool_;
    glm::mat4 prevViewProj_{1.0f};
    bool havePrevViewProj_ = false;
    // ADR-912: the `Scene::camera.cutSerial` the last frame was drawn with; a different one is a cut.
    std::uint32_t lastCutSerial_ = 0;
    double previousRenderTime_ = -std::numeric_limits<double>::infinity();
    // ADR-360: the previous frame's render time, captured before `previousRenderTime_` is
    // overwritten, so the wind's contribution to the velocity target is a real difference.
    float windPrevTime_ = 0.0f;
    QualityTier tier_ = QualityTier::Realtime;
    QualitySettings qualitySettings_ = QualitySettings::forTier(QualityTier::Realtime); // what the frame draws with
    QualitySettings requestedQuality_ = QualitySettings::forTier(QualityTier::Realtime); // ADR-2200: what was asked for
    DraftRequest draft_;                                                                  // ADR-2200: Full by default
    PassToggles toggles_;
    bool clusterStats_ = false; // ADR-114
    bool draftCityLights_ = true; // ADR-2515
    [[nodiscard]] bool draftCityLightsOn() const;
    // Compute passes this frame's encoding counted for itself (the froxel build). The rest are
    // read off the subsystems in collectFrameTimings(), which runs more than once per frame.
    std::uint32_t clusterDispatches_ = 0;
    AuxDebugView auxDebugView_ = AuxDebugView::None;
    bool velocityOnDemand_ = false; // ADR-1492
    bool velocitySkipped_ = false;
    float auxDebugScale_ = 0.0f;
    bool warnedOverdrawScope_ = false; // the overdraw view's partial-coverage warning, once per run
    gpu::RenderTarget post_[2];      // ping-pong HDR colour targets for post layers
    gpu::GpuTexture spectrum_;       // binCount x 1 RGBA16F audio spectrum for user shaders
    std::size_t spectrumBins_ = 0;
    std::vector<std::uint16_t> spectrumStaging_;
    gpu::GpuTexture waveform_;       // ADR-3395: 2048 x 1 RGBA16F, made for the first frame with a layer
    std::vector<std::uint16_t> waveformStaging_;
    std::uint32_t engineReloads_ = 0;
    scene::TextureId environmentTexture_ = scene::kInvalidTexture;
    const scene::Scene* environmentScene_ = nullptr;
    std::uint64_t environmentIdentity_ = 0;
    std::uint64_t environmentVersion_ = ~0ull;
    // ADR-036: the procedural sky is rebuilt only when its resolved parameters change.
    std::uint64_t skyHash_ = 0;
    bool skyBuilt_ = false;
    // ADR-1022: the sky the cube on screen was built from, and at what sizes, so a sky that has
    // moved by less than scene::skyWithinRebuildTolerance keeps it.
    scene::SkyRuntime builtSky_{};
    std::uint32_t builtSkyCube_ = 0;
    std::uint32_t builtSkyPrefiltered_ = 0;
    // ADR-233: and, in the live editor only, not on every frame of the drag that is changing them.
    // The full IBL chain -- cube, irradiance, GGX prefilter, all of it blocking -- costs 40-70 ms
    // on this machine, and `processSky`'s own header says it is load-time work. A lighting drag
    // called it sixty times a second.
    double interactiveEnvBudgetMs_ = 0.0; // 0 = rebuild whenever the hash moves (offline, always)
    scene::RebuildDeferral skyDeferral_;
    std::chrono::steady_clock::time_point lastSkyPollTime_{};
    // ADR-919: the cube sizes the tier's floor was last reported raising the sky to, so the line is
    // said when the raise starts or changes -- not on every rebuild of a sky that is animating.
    std::uint32_t loggedSkyFloorCube_ = 0;
    std::uint32_t loggedSkyFloorPrefiltered_ = 0;
    // ADR-1070: the live schedule, the build in flight and the hash it is building.
    LiveSkyLighting liveSky_{};
    std::unique_ptr<SkyBuildJob> skyJob_;
    std::uint64_t skyJobHash_ = 0;
    std::chrono::steady_clock::time_point lastSkyJobStart_{};
    std::uint64_t liveSkyBuilds_ = 0;
    // Returns true when the live schedule owns this frame's sky (the blocking path is skipped).
    bool serviceLiveSky(const scene::SkyRuntime& sky, std::uint64_t hash, const EnvironmentSettings& settings);
    bool initialised_ = false;
    gpu::ErrorWindow initErrors_; // ADR-3274: the GPU errors since this renderer's init began

    gpu::RenderTarget hdr_;
    // ADR-1286, ADR-1603: the refraction copy -- the lit opaque frame as it stood before the refraction phase (the
    // cinematic water and the refractive procedural surfaces), one copy for both. Bound to the water's own group and,
    // through `frameBindGroupRefract_`, to frame binding 18.
    wgpu::Texture refractionCopy_;
    // ADR-2022: whether the copy was made with RenderAttachment usage, which only a frame that draws blended meshes
    // into it (a water surface's `reflectBlended`) asks for; every other frame's copy is the texture it always was.
    bool refractionCopyRenderable_ = false;
    wgpu::TextureView refractionCopyView_;
    wgpu::Sampler refractionSampler_;      // frame binding 19: linear, clamped
    wgpu::BindGroup frameBindGroupRefract_; // the frame group with the copy at 18 (the others bind a placeholder)
    bool refractionLogged_ = false;         // the phase's state as last logged
    AuxTarget normalRough_;
    AuxTarget velocity_;
    AuxTarget emission_;
    AuxTarget ids_;
    AuxTarget linearDepth_;
    AuxTarget prepassNormal_; // ADR-1813
    // ADR-3446: the see-through meshes alone, for the clouds' composite. Made the first frame that needs them.
    AuxTarget seeColour_;
    AuxTarget seeRawDepth_;
    AuxTarget seeLinear_;
    std::array<AuxTarget, kAuxTargetCount> seeAux_; // the masked auxiliary writes of that pass, thrown away
    wgpu::BindGroup seeLinearGroup_;
    wgpu::RenderPipeline seeDepthPipeline_; // every covering fragment of a blended mesh, undithered
    wgpu::Texture hdrOutput_;
    wgpu::BindGroupLayout frameLayout_;
    wgpu::BindGroupLayout objectLayout_;
    wgpu::BindGroupLayout materialLayout_;
    wgpu::BindGroupLayout surfaceMaterialLayout_; // ADR-3345: materialLayout_ and two uniforms
    wgpu::PipelineLayout surfacePipelineLayout_;
    wgpu::BindGroupLayout iblLayout_;
    wgpu::BindGroupLayout tonemapLayout_;
    wgpu::PipelineLayout scenePipelineLayout_;
    wgpu::PipelineLayout tonemapPipelineLayout_;
    wgpu::RenderPipeline litOpaqueCull_;
    wgpu::RenderPipeline litOpaqueNoCull_;
    wgpu::RenderPipeline litBlend_;
    // ADR-1642: the same three with MAT_PROGRAM_TEXTURES, for entities whose program samples a texture.
    wgpu::RenderPipeline entityRefractCull_;   // ADR-1819
    wgpu::RenderPipeline entityRefractNoCull_; // ADR-1819
    wgpu::RenderPipeline entityRefractDepth_;  // ADR-1819: the depth lay-down
    wgpu::RenderPipeline entityRefractDepthCull_; // ADR-3365: the same without back faces
    bool entityRefractFailed_ = false;
    // ADR-1805: with deferral on, the four are built on Dawn's workers (colour culled and not, depth culled and not) and
    // glass draws with what there is meanwhile.
    bool deferOnDemand_ = false;
    std::array<std::shared_ptr<gpu::BackgroundPipeline>, 4> entityRefractBuilding_;
    std::uint32_t entityRefractBuildingFeatures_ = 0;
    std::uint32_t entityRefractFeatures_ = 0x3FFu; // ADR-1819: the lit features the refraction pipelines keep
    std::unique_ptr<GlossySsr> glossySsr_;  // ADR-1820: the pyramid and the SSR draws' group 3
    wgpu::RenderPipeline entitySsrCull_;    // ADR-1820
    wgpu::RenderPipeline entitySsrNoCull_;  // ADR-1820
    bool entitySsrFailed_ = false;
    std::uint32_t entitySsrFeatures_ = 0x3FFu;
    std::array<std::shared_ptr<gpu::BackgroundPipeline>, 2> entitySsrBuilding_;
    std::uint32_t entitySsrBuildingFeatures_ = 0;
    bool glossySsrLogged_ = false;
    bool waterLogged_ = false; // ADR-2020: the first frame's "water: K surface(s), C cinematic"
    bool glossySsrDrawn_ = false;
    std::array<wgpu::BindGroupEntry, 6> iblEntries_{}; // ADR-1820: the IBL group's entries, for the SSR's group 3
    wgpu::RenderPipeline litTexturedOpaqueCull_;
    wgpu::RenderPipeline litTexturedOpaqueNoCull_;
    wgpu::RenderPipeline litTexturedBlend_;
    bool litTexturedFailed_ = false;
    wgpu::RenderPipeline gridPipeline_;
    wgpu::RenderPipeline skyboxPipeline_;
    // ADR-230: the atmospheric sky layer, drawn immediately after the sky. Its own pipeline rather
    // than lines inside the skybox's, because it must draw when the skybox does not, must bloom at
    // its own weight rather than through `Environment::skyBloom`, and must be skippable entirely.
    wgpu::RenderPipeline atmospherePipeline_;
    // Whether anything is live this frame; written when the frame block is packed and read at the
    // draw site, so the toggle removes the uniform content and the fragment work together.
    bool drawAtmosphere_ = false;
    // ADR-918: the surface fog's colour from the sky. `fogSkyMap_` is group 0 binding 16 in the
    // passes that fog surfaces; `fogSkyPlaceholder_` stands in for it in the groups whose passes run
    // before the map is written, and in the map's own pass, which may not sample what it renders.
    wgpu::RenderPipeline fogSkyPipeline_;
    gpu::GpuTexture fogSkyMap_;
    gpu::GpuTexture fogSkyPlaceholder_;
    wgpu::Sampler fogSkySampler_; // binding 17: linear, repeating in azimuth, clamped in elevation
    bool drawFogSky_ = false;     // written when the frame block is packed, read before the scene pass
    wgpu::RenderPipeline depthOnlyPipeline_;   // entities and meshed SDFs, depth prepass and shadows
    wgpu::RenderPipeline depthNormalPipeline_; // ADR-1813: the same, writing the prepass normal for GTAO
    // ADR-3365: the prepass's pair for a surface whose back faces the colour pass leaves out.
    wgpu::RenderPipeline depthCullPipeline_;
    wgpu::RenderPipeline depthNormalCullPipeline_;
    wgpu::RenderPipeline linearDepthPipeline_; // Depth24Plus -> R32Float view-space distance
    // ADR-2254: traced-opaque mode. Created on the first traced frame, so a renderer that never gets one compiles
    // nothing more and binds nothing more.
    std::shared_ptr<const TracedFrame> traced_;
    bool offlineDeliverable_ = false;
    bool splitSubmissions_ = false;        // ADR-2445
    std::uint32_t frameSubmissions_ = 0;   // ADR-2445: buffers submitted by splits this frame (0 when not splitting)
    void splitSubmission(wgpu::CommandEncoder& encoder, const char* endedSegment);
    bool simulateOnly_ = false;
    wgpu::BindGroupLayout tracedLayout_;
    wgpu::RenderPipeline tracedDepthPipeline_;
    wgpu::RenderPipeline tracedColorPipeline_;
    std::array<wgpu::Texture, 4> tracedTextures_{};
    wgpu::BindGroup tracedGroup_;
    [[nodiscard]] Result<void> ensureTracedResources(std::uint32_t width, std::uint32_t height);
    void uploadTracedFrame(const TracedFrame& frame);
    // The auxiliary view is drawn *after* the tone map, straight onto the target, so one pipeline
    // per target format -- the same reason the tone map itself is a map rather than a pipeline.
    // Drawing it before the tone map, which is where it used to live, meant every diagnostic went
    // through exposure and a filmic curve on its way to the screen: a normal encoded as 0.5 arrived
    // as something else, an identifier's palette moved with the scene's brightness, and a depth
    // could not be read as a number at all. See the pass in `render`.
    wgpu::ShaderModule auxDebugModule_;
    wgpu::PipelineLayout auxDebugPipelineLayout_;
    std::unordered_map<std::uint32_t, wgpu::RenderPipeline> auxDebugPipelines_;
    wgpu::BindGroupLayout auxDebugLayout_;
    wgpu::BindGroup auxDebugGroup_;
    wgpu::Buffer auxDebugUniforms_;
    wgpu::ShaderModule pbrModule_;
    wgpu::ShaderModule tonemapModule_;
    std::unordered_map<std::uint32_t, wgpu::RenderPipeline> tonemapPipelines_;

    // ADR-115: overdraw / fragment-density counting. `overdrawBuffer_` is a viewport-sized array of
    // atomic<u32>, one per pixel, resized alongside the other auxiliary targets; the counting pass
    // that writes it is encoded only while the view is selected (see render()).
    wgpu::ShaderModule overdrawModule_;
    wgpu::BindGroupLayout overdrawLayout_;      // group 2: the storage buffer alone
    wgpu::PipelineLayout overdrawPipelineLayout_;
    wgpu::RenderPipeline overdrawCountPipeline_;
    wgpu::Buffer overdrawBuffer_;
    std::uint64_t overdrawBufferBytes_ = 0;
    wgpu::BindGroup overdrawGroup_;

    wgpu::Buffer frameUniforms_;
    wgpu::Buffer lightBuffer_;        // group 0 binding 1: the packed scene lights
    wgpu::Buffer clusterBuffer_;      // group 0 binding 2: froxel counts then index lists
    wgpu::Buffer clusterParams_;      // the cluster build pass's own uniforms
    wgpu::BindGroupLayout clusterLayout_;
    wgpu::ComputePipeline clusterPipeline_;
    wgpu::BindGroup clusterBindGroup_;
    wgpu::ShaderModule clusterModule_;
    gpu::GpuTexture linearDepthDefault_; // 1x1 stand-in before the first frame's prepass
    // ADR-715: group 0 binding 12, the terrain's baked height (RG32F since ADR-717: ground, basin). `terrainHeight_` is the
    // uploaded bake, re-created only when `Scene::terrainGround`'s field hash moves;
    // `terrainHeightDefault_` is the 1x1 bound when the scene has none.
    gpu::GpuTexture terrainHeight_;
    gpu::GpuTexture terrainHeightDefault_;
    std::uint64_t terrainHeightHash_ = 0;
    const void* terrainHeightField_ = nullptr;
    gpu::GpuTexture ltc1_;            // group 0 bindings 8/9: the linearly-transformed-cone table
    gpu::GpuTexture ltc2_;
    wgpu::Sampler ltcSampler_;
    std::vector<GpuLight> lightStaging_;
    std::vector<std::uint32_t> clusterStaging_;
    std::vector<const scene::PunctualLight*> lightOrder_;
    wgpu::Buffer objectUniforms_;
    // Slots in objectUniforms_ / objectStaging_. Zero until init() allocates the first buffer.
    std::uint32_t objectCapacity_ = 0;
    // Grows the object slot buffer (and the staging mirror, and every bind group that names it) to
    // hold at least `objects` slots. Cheap and idempotent when it already does. ADR-128.
    void ensureObjectCapacity(std::uint32_t objects);
    // ADR-703 (FXL): the per-entity effect records, group 1 binding 2 of every pipeline that uses the
    // object layout (the entity passes, the skinned ones, meshed SDFs, water, the sky draws). Grows
    // like the object buffer and never shrinks; record 0 is neutral. At least one record always
    // exists, so the binding is valid on a frame with no lane effect at all.
    wgpu::Buffer entityFxBuffer_;
    std::uint32_t entityFxCapacity_ = 0; // records
    void ensureEntityFxCapacity(std::uint32_t records);
    // Makes the object bind group (and hands the skinned path its copy) from the current object and
    // effect-record buffers. Called by both growth routines, so neither can leave the other's
    // buffer bound stale.
    void rebuildObjectBindGroups();
    // ADR-703 (LIGHTMOD): this frame's effect pool lights as the light type `updateLights` orders,
    // storage owned here so `lightOrder_` can point at it without allocating.
    std::array<scene::PunctualLight, world::kEffectLightBudget> effectLightScratch_{};
    // Whether this entity can be drawn at all: visible, with a mesh that reached the GPU. It is a
    // member rather than a lambda inside render() because two places ask -- the entity loop, and
    // ensureObjectCapacity's count of how many slots the frame needs -- and a second copy of this
    // predicate drifting from the first is how the buffer ends up one slot short of the loop.
    // Meaningless before uploadMeshes() has run for the scene in question.
    [[nodiscard]] bool drawable(const scene::Entity& entity) const;
    wgpu::Buffer tonemapUniforms_;
    wgpu::BindGroup frameBindGroup_;
    // The same group with the shadow atlas and the AO target replaced by placeholders, for the
    // passes that write them (a pass may not sample what it renders into).
    wgpu::BindGroup frameBindGroupAux_;
    // And once more for the shadow-mask pass (ADR-087), which needs the real atlas and the real
    // linear depth -- it computes the shading pass's own shadow terms -- but must not bind the
    // mask it is writing.
    wgpu::BindGroup frameBindGroupMask_;
    std::array<wgpu::BindGroup, kMaxShadowViews> shadowFrameGroups_{};
    wgpu::BindGroupLayout linearDepthLayout_;
    wgpu::BindGroup linearDepthGroup_;
    wgpu::TextureView linearDepthBoundView_;
    wgpu::BindGroup objectBindGroup_;
    wgpu::BindGroup tonemapBindGroup_;
    wgpu::BindGroup iblBindGroup_;
    wgpu::TextureView tonemapBoundView_;
    std::unordered_map<WGPUTextureView, wgpu::BindGroup> tonemapGroups_;

    // Defaults for absent textures and IBL.
    gpu::GpuTexture whiteSrgb_;
    // ADR-1642: material bind group bindings 9..11, and each program texture's layer by key.
    gpu::GpuTexture programTexturesSrgb_;
    gpu::GpuTexture programTexturesLinear_;
    wgpu::Sampler programTextureSampler_;
    std::unordered_map<std::string, int> programTextureLayers_;
    std::uint64_t programTextureVersion_ = ~0ull;
    gpu::GpuTexture whiteLinear_;
    gpu::GpuTexture flatNormal_;
    gpu::GpuTexture blackCube_;
    wgpu::TextureView blackCubeView_;
    gpu::GpuTexture blackLut_;
    wgpu::Sampler iblSampler_;
    wgpu::Sampler skySampler_; // ADR-049: as iblSampler_, but wrapping in longitude
    wgpu::Sampler tonemapSampler_; // ADR-137: the tonemap's upscale from a scaled scene target
    // ADR-137: what the caller asked for, which is what the tonemap writes into. The scene target
    // may be smaller; `stats_` reports the scene's size, not this one.
    std::uint32_t outputWidth_ = 0;
    std::uint32_t outputHeight_ = 0;
    IblResources ibl_;

    std::vector<GpuMesh> meshes_;
    // ADR-351: parallel to `meshes_`, by MeshId. A mesh with no chain carries an empty GpuMeshLod,
    // which costs three empty vectors and keeps the lookup a subscript rather than a map.
    std::vector<GpuMeshLod> meshLods_;
    // Whether this frame's scene had any chain at all. The whole selection pass is skipped when it
    // did not, so a scene that never asked for LOD pays nothing and -- more to the point -- cannot
    // be changed by it.
    bool anyMeshLod_ = false;
    RepresentationSelector representation_;
    // What the selector's memory was last keyed to. Identity as well as count, because every fresh
    // Scene starts at a recycled address and two different scenes can have the same entity count.
    std::uint64_t lodSceneIdentity_ = 0;
    std::size_t lodEntityCount_ = 0;
    // What the selector actually decided this frame, for the diagnostics and the tests: one entry
    // per rung of every chain-bearing mesh, counted across entities.
    struct EntityLodStats {
        std::uint32_t drawables = 0;      // entities offered to the selector
        std::uint32_t demoted = 0;        // entities drawn at a rung below LOD0
        std::uint32_t changed = 0;        // entities whose rung differs from last frame's
        std::uint32_t held = 0;           // entities the dead zone kept where they were
        std::uint64_t sourceTriangles = 0; // what LOD0 would have submitted for those entities
        std::uint64_t drawnTriangles = 0;  // what the chosen rungs did submit
        std::array<std::uint32_t, 8> rungCounts{};
    };
    EntityLodStats entityLod_{};
    // The scene the uploaded meshes/textures came from: its address AND its identity, because a
    // recycled address is not the same scene (scene::SceneIdentity).
    const scene::Scene* meshScene_ = nullptr;
    std::uint64_t meshIdentity_ = 0;
    std::uint64_t meshVersion_ = ~0ull;
    std::vector<gpu::GpuTexture> textures_;
    const scene::Scene* textureScene_ = nullptr;
    std::vector<bool> textureIsNormal_;             // of the upload under way
    const void* textureUploadFor_ = nullptr;        // the prep a piecewise upload is taking its chains from
    std::uint64_t textureIdentity_ = 0;
    std::uint64_t textureVersion_ = ~0ull;
    std::unordered_map<std::uint64_t, wgpu::BindGroup> materialBindGroups_;
    // ADR-3124: per texture in textures_, its compression key and state; the compressor, created on first use.
    struct TextureSlot {
        Hash128 key;
        bool eligible = false;   // compressible and compression on: a key was requested
        bool compressed = false; // textures_[i] is the ASTC upload
    };
    std::vector<TextureSlot> textureSlots_;
    struct ProgramArraySlot {
        std::vector<Hash128> keys; // one per layer, in layer order; empty = not eligible
        bool compressed = false;
    };
    ProgramArraySlot programSrgbSlot_;
    ProgramArraySlot programLinearSlot_;
    TextureCompressionSettings compressionSettings_;
    std::unique_ptr<assets::TextureCompressor> compressor_;
    std::uint64_t compressorGeneration_ = ~0ull;
    [[nodiscard]] bool compressionActive() const;
    void retainCompressedKeys();
    std::vector<std::uint8_t> objectStaging_;
    scene::WaterPlungeFinder waterPlunges_; // ADR-3199
    std::vector<WaterUniforms> waterUniforms_; // ADR-099; rebuilt each frame from Scene::waters
    // Previous-frame model matrices by entity name, so velocity survives reordering (ADR-035).
    std::unordered_map<std::string, glm::mat4> prevModels_;
    std::unordered_map<std::string, glm::mat4> prevModelsNext_;
    const scene::Scene* temporalScene_ = nullptr;
    std::uint64_t temporalSceneIdentity_ = 0; // ADR-1394: with the address, which a new project's scene can reuse
    // The camera the freeze is holding (PassToggles::cameraMotion).
    glm::mat4 frozenView_{1.0f};
    glm::mat4 frozenProjection_{1.0f};
    glm::vec3 frozenCameraPosition_{0.0f};
    bool haveFrozenCamera_ = false;

    std::string diagnosticEntity_;
    bool diagnosticRecords_ = true;       // ADR-1081
    bool diagnosticRecordsBuilt_ = false; // ADR-1081: this frame's records exist
    RendererDiagnosticFrame diagnosticFrame_;
    std::optional<RenderObjectDiagnostic> previousDiagnosticObject_;
    RendererDiagnosticFrame previousDiagnosticFrame_;
    RenderStats stats_;
};

} // namespace avgen::rendering
