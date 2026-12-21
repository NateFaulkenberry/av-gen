#pragma once

// Procedural materials (ADR-030, layered in ADR-036): an interpreted op program evaluated per
// fragment by `shaders/material.wgsl` (and on the CPU by evaluateMaterialProgram for tests).
//
// A program is a **base** plus up to kMaxMaterialLayers layers. The base's ops run first over a
// register file of kMaterialRegisters vec4 registers and produce the surface values; each layer
// then runs its own ops (over the *same* register file, so a layer can reuse what the base
// computed) and is composited over the running result with height-aware blending rather than a
// linear mix. base.ops.size() + sum(layer ops) may not exceed kMaxMaterialOps.
//
// Registers r0..r7 start as zero. Op semantics (a = reg[srcA], b = reg[srcB], c = reg[srcC],
// out = reg[dst], k = constant vec4, k2..k4 = constant2..4, f = float `value`):
//   Input     : out = input(kind)   (kinds below; vec4 with the natural components)
//   Constant  : out = k
//   Gradient  : out = vec4(saturate(dot(a.xyz, k.xyz) * f + k.w))          (axis gradient of a position)
//   Noise     : out = vec4(fbm3(a.xyz * f + k.xyz, seed))                  (0..1)
//   Voronoi   : out = vec4(voronoiF1(a.xyz * f + k.xyz, seed))
//   VoronoiEdge: out = vec4(F2 - F1, F1, the nearest cell's hash, F2) of a.xyz * f + k.xyz (ADR-1069)
//   Quantize  : c = floor(a.xyz * f + k.xyz); out = vec4((c + 0.5 - k.xyz) / f, hash01(c, seed)) -- the centre of
//               a's square cell, in a's own units, and a uniform per-cell random (ADR-1162); f <= 0 passes a through
//   Fresnel   : out = vec4(pow(1 - saturate(dot(normal, view)), f))         (uses the fragment's N/V)
//   Ramp      : out = ramp(a.x) with 3 stops k0 (t=0), k1 (t=0.5), k2 (t=1)  (k0 = constant, k1 = constant2, k2 = constant3)
//   OklabRamp : out.rgb = four stops k, k2, k3, k4 (linear RGB) blended in OKLab, out.w linear (ADR-1470): f >= 0
//               (the default 1) clamps t = a.x to [0, 1], stops at 0, 1/3, 2/3, 1; f < 0 is cyclic, t = fract(a.x) with
//               the stops at 0, 1/4, 1/2, 3/4 and k again at 1. The packer uploads the stops converted to OKLab
//   Remap     : out = (a - k.x) / (k.y - k.x) * (k.w - k.z) + k.z, clamped when f > 0.5
//   Multiply  : out = a * b        Add: out = a + b        Mix: out = mix(a, b, f)  (MixBy: mix(a, b, reg[srcC].x))
//   Power     : out = pow(max(a, 0), f)
//   Smoothstep: out = smoothstep(k.x, k.y, a)
//   Threshold : out = step(f, a)
//   HueShift  : out.rgb = hueShift(a.rgb, f + b.x)  (OKLCH; b optional = 0)
//   Saturate  : out.rgb = saturate(a.rgb, f)
//   Palette   : out.rgb = cosinePalette(a.x + f) with k = a-term, constant2 = b, constant3 = c, constant4 = d
//   Field     : out = fieldColor(fieldSlot, worldPos) (scalar fields -> vec4(s), vector -> v)
// ADR-036 ops (exact formulas in docs/procedural-materials.md; material_program.cpp is the
// reference implementation both sides follow):
//   Triplanar      : fbm3 on the three world planes of a.xyz * f + k.xyz, blended by
//                    triplanarWeights(normal, k2.x) -> vec4(s)
//   WorldProject   : out = vec4(worldPosition * f + k.xyz, 1)
//   ObjectProject  : out = vec4(localPosition * f + k.xyz, 1)
//   HeightBlend    : out = vec4(heightBlendWeight(a.x, b.x, c.x, f))
//   DetailNormal   : out = vec4(reorientNormal(a.xyz, b.xyz), 0)   (Barre-Brisebois & Hill RNM)
//   CurvatureMask  : out = vec4(smoothstep(k.x, k.y, curvature * f))
//   EdgeWear       : convex curvature broken up by noise
//   DecalBox       : out = vec4(u, v, mask, mask) for an axis-aligned world box (k.xyz = centre,
//                    k2.xyz = half extents, f = edge softness)
//   Anisotropy     : view-azimuth effective roughness of an anisotropic lobe (a.x = roughness,
//                    f = anisotropy, k.xyz = the brush direction)
//   RoughnessFilter: Kaplanyan specular anti-aliasing from normalVariance (a.x = roughness,
//                    f = variance scale)
//   MicroDetail    : noise whose amplitude fades with the screen-space footprint, so it never aliases
// ADR-1642 ops (texture inputs; the program's `textures` name the images):
//   TextureTriplanar      : the named texture projected on the three world planes of worldPosition * f + k.xyz,
//                           blended by triplanarWeights(normal, k2.x) -> rgba (linear; an sRGB image is decoded)
//   TextureTriplanarNormal: the named normal map, the same projection, its tangent-space x/y laid on each plane's
//                           world axes and added to the surface normal (UDN), returned as the tangent-space normal
//                           the shader applies (in the fragment's own tangent frame) -> (xyz, 1)
//   For both, k2 = (blend sharpness (0 = 4), green sign (< 0: a DirectX map), mip bias, normal strength (0 = 1)).
//   ADR-1905, k3 = (hex, macro, macro scale, layer), all 0 by default (the plain repeating read):
//     hex   0..1: hex-tile stochastic blending (Mikkelsen 2022) -- each cell of a triangle grid (~0.67 tiles) reads the
//           image shifted by a hash and turned by up to +-180 x hex degrees, blended across narrow seams; a normal
//           map's x/y are turned back, so it stays consistent
//     macro 0..1: the colour scaled by 1 +- 0.8 x macro x a world-space fBm over `macro scale` tiles (0 = 8)
//     layer 0..1: a second read of the same image 4.3x larger, turned 40 degrees, mixed in at 0.4 x layer (colour)
//   They read no register: the shader samples them once, before the interpreter loop (as Field ops, ADR-050),
//   at most kMaxMaterialTextureOps of them per program.
// Outputs: baseColor (rgb), metallic (x), roughness (x), emission (rgb x emissionIntensity),
// opacity (x), normal (xyz, tangent space), occlusion (x), height (x); -1 = keep the material's
// value.

#include "core/error.hpp"

#include <glm/glm.hpp>
#include <nlohmann/json_fwd.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::scene {

enum class MaterialOpKind : std::uint8_t {
    Input, Constant, Gradient, Noise, Voronoi, Fresnel, Ramp, Remap, Multiply, Add, Mix, MixBy, Power,
    Smoothstep, Threshold, HueShift, Saturate, Palette, Field,
    // ADR-036. Appended: the enum order is the wire format.
    Triplanar, WorldProject, ObjectProject, HeightBlend, DetailNormal, CurvatureMask, EdgeWear,
    DecalBox, Anisotropy, RoughnessFilter, MicroDetail,
    // Appended: reorders a register's components. Every op that takes a scalar takes it from a
    // register's x channel, and most of the values worth masking with arrive somewhere else -- the
    // y of a normal, the y of a world position, the second half of a uv. Without this, a program
    // can carry exactly one maskable scalar, which is one fewer than terrain needs.
    Swizzle,
    // ADR-1069, appended: Worley F2 - F1, the distance to a cell's edge -- polygons rather than blobs (salt crust,
    // cracked mud, ice). out = vec4(F2 - F1, F1, cellHash, F2) of (a.xyz * value + constant.xyz).
    VoronoiEdge,
    // ADR-1162, appended: squares. out.xyz = the centre of a's cell on a lattice of f cells per unit (offset by
    // constant.xyz), out.w = a uniform random per cell. A `field`-free way to make anything blocky: quantise a
    // position, then sample noise there (constant per cell) or threshold the cell random against a mask.
    Quantize,
    // ADR-1470, appended: a four-stop gradient blended in OKLab (no grey or dark midpoints between saturated stops),
    // optionally cyclic, so a colour field can run through a palette's roles in one op.
    OklabRamp,
    // ADR-1642, appended: an image the program names, projected triplanar in world space (colour, and a normal map).
    TextureTriplanar, TextureTriplanarNormal,
    // ADR-1976, appended: a tile's border that survives distance. a = the local position (on a box: its own half
    // extents); constant.xy = the top face's half extents (x, z); constant.z = the border's authored width, in local
    // units; constant.w = the half thickness (the top face is a.y >= constant.w - 1e-3); value = the least width in
    // PIXELS the border may have. Per axis the band is max(constant.z, value x the pixel's local footprint on that axis)
    // wide, antialiased over one pixel, so up close it is the authored line and far off it never thins below `value`
    // pixels: the squares still read from altitude instead of aliasing into moire. constant2.x = subdivisions per side
    // (0 or 1 = none): a coarse ring's block draws the borders of the fine tiles it stands for, so the lattice reads
    // the same across rings. Where a (sub)tile is under 4 pixels the coverage eases to its mean over the tile (gone by
    // 2 pixels), so a pattern finer than the pixels is prefiltered rather than aliased. out = (border coverage 0..1,
    // the distance to the nearest edge in pixels, top-face mask, the (sub)tile's size in pixels).
    TileBorder,
    // ADR-1970: a "tiles" generator's contour edges and its crest (ADR-1953), decoded from the record. a = the local
    // position, b = `instanceEmissive` (whose alpha carries the crest and the four sides a contour level drops across).
    // constant = (half x, half z, band in local units, 0), value = the band's minimum in pixels -- tileBorder's band,
    // drawn only on the flagged sides. out = (contour coverage 0..1, crest 0..1, flagged sides / 4, 1 if any side).
    TileContour,
};
[[nodiscard]] const char* materialOpKindName(MaterialOpKind kind);
[[nodiscard]] std::optional<MaterialOpKind> materialOpKindFromName(std::string_view name);

enum class MaterialInput : std::uint8_t {
    WorldPosition, LocalPosition, Normal, Uv, ObjectId, InstanceIndex, InstanceId, InstanceRandom, InstanceColor,
    InstanceEmissive, Time, Audio, AudioBands, BeatPhase, ViewDirection, Depth,
    // ADR-036 geometric inputs. ObjectPosition is LocalPosition and CameraDistance is Depth under
    // the names ADR-036 uses; both spellings exist so a program reads the way the ADR is written.
    Curvature, Convexity, Concavity, Cavity, Occlusion, Height, NormalVariance, ObjectPosition,
    TriplanarWeights, CameraDistance, MaterialId, Footprint,
    // ADR-904. Appended. The material's own emission as this instance shows it with no program:
    // emissive colour x intensity x the instance's variation (rgb), w = 1. With it a program can shape
    // the material's emission -- a mask, a ramp -- instead of asserting a colour of its own.
    MaterialEmission,
    TileGlow, // ADR-1963: environment.tileDynamics.glow (path, contour, crest, pads), 1 = as authored
    LandingGlow, // ADR-1960: rgb = the landing glow's colour x gain, w = its gain (environment.tileDynamics)
    WaterBody,   // ADR-1965: a tiles record's water body, one-hot (sea, river, pond) and the class, from instanceEmissive.w
    KeyLightDirection, // ADR-1967: xyz towards the key light (the sun, or the moon at night), w = 1 when one is up
    KeyLightColor,     // ADR-1967: rgb = the key light's colour x intensity, w = its luminance
    SkyAmbient,        // ADR-1967: rgb = the sky's ambient colour, w = 1 when the analytic sky is drawn
};
[[nodiscard]] const char* materialInputName(MaterialInput input);
[[nodiscard]] std::optional<MaterialInput> materialInputFromName(std::string_view name);
// Audio: (rms, bass, mid, treble); AudioBands: (lowMid, highMid, centroid, flux); BeatPhase: (phase, pulse, onset, bar)

struct MaterialOp {
    MaterialOpKind kind = MaterialOpKind::Constant;
    bool enabled = true;
    int dst = 0;                  // register 0..7
    int srcA = 0;
    int srcB = 0;
    int srcC = 0;
    float value = 1.0f;
    glm::vec4 constant{0.0f};
    glm::vec4 constant2{0.0f};
    glm::vec4 constant3{0.0f};
    glm::vec4 constant4{0.0f};
    std::uint32_t seed = 1;
    MaterialInput input = MaterialInput::WorldPosition;
    std::string field;            // Field op: field name
    std::string texture;          // ADR-1642 texture ops: the name of one of the program's `textures`
};
constexpr int kMaxMaterialOps = 96;   // ADR-1863 (ADR-1661 made it 64, ADR-036 48, from 16); shared by the base and every layer
constexpr int kMaterialRegisters = 8;
// Distinct fields one program may name (ADR-050). Field ops are evaluated once each, before the
// interpreter's loop, because the field evaluator inlined into that loop costs every material
// program 2.2x whether or not it uses one -- see docs/performance.md.
constexpr int kMaxMaterialFields = 4;
constexpr int kMaxMaterialLayers = 4;
// ADR-1642: texture ops one program may hold (each is sampled once, before the interpreter loop, into its own slot),
// and the distinct images it may name.
constexpr int kMaxMaterialTextureOps = 4;
constexpr int kMaxMaterialTextures = 8;

// ADR-1642: an image a program samples by name. `path` is as authored: relative to the file the program came from
// (a `.material.json`, or the scene that holds it inline). `resolvedPath` is where it was found, set when the program
// is loaded and never written back. A colour image (albedo) is sRGB; a data image (normal, roughness, a mask) linear.
struct MaterialTexture {
    std::string name;
    std::string path;
    bool srgb = true;
    std::filesystem::path resolvedPath; // runtime only
    // ADR-3150: a greyscale image whose grey becomes this image's alpha at load (resampled to its size): a terrain
    // set's height map rides in its colour map, so the height costs no texture read of its own. "" = the image's own
    // alpha. Set by generated programs only (not part of the material file format).
    std::string alphaPath;
    std::filesystem::path resolvedAlphaPath; // runtime only
    [[nodiscard]] bool operator==(const MaterialTexture& o) const {
        return name == o.name && path == o.path && srgb == o.srgb && alphaPath == o.alphaPath;
    }
};
// Fills each texture's `resolvedPath` from `base` (the directory its program's file is in) where it is still empty.
void resolveMaterialTexturePaths(std::vector<MaterialTexture>& textures, const std::filesystem::path& base);
// ADR-1642: one decoded program texture in Scene::programTextures. `key` is materialTextureKey(texture).
struct TextureData;
struct ProgramTexture {
    std::string key;
    bool srgb = true;
    std::shared_ptr<const TextureData> image;
};
[[nodiscard]] std::string materialTextureKey(const MaterialTexture& texture);

// One layer over the base (ADR-036). Its ops run after the base's, over the same registers, and
// the values it names are composited with `heightBlendWeight(runningHeight, height, mask, range)`.
// An output register of -1 means the layer leaves that channel alone.
struct MaterialLayer {
    std::string name;
    bool enabled = true;
    std::vector<MaterialOp> ops;
    int maskRegister = -1;      // -1 = mask 1 (the layer applies wherever its height allows)
    int heightRegister = -1;    // -1 = height 0
    float blendRange = 0.1f;    // width of the height transition; 0 = a hard height threshold
    int baseColorRegister = -1;
    int metallicRegister = -1;
    int roughnessRegister = -1;
    int emissionRegister = -1;
    float emissionIntensity = 1.0f;
    int normalRegister = -1;    // tangent-space normal
    int occlusionRegister = -1;
};

// Where a program runs at all. A gated program runs only on instances whose `instanceRandom[lane]`
// is below `below`, and only on fragments between `near` and `far` metres from the camera; on every
// other fragment the surface is the material with NO program -- not a program that happens to
// write nothing, but the program-less path, bit for bit, and at its cost. That difference is why
// this exists rather than a `threshold` op or a `cameraDistance` fade inside the program: a program
// that masks itself to zero still pays for every op and still takes the program path's
// ambient-occlusion read on every fragment it covers, which on Glowmere's forest was a third more
// scene-pass time spent on trees and distances where the program drew nothing.
//
// A program should fade its own effect to nothing at the band's edges, so that crossing one is
// invisible; the gate is where it stops paying, not where the effect stops.
// lane -1 = no instance test; near 0 = no near edge; far 0 = no far edge.
struct MaterialGate {
    int lane = -1;       // 0..3: which instanceRandom component is tested
    float below = 1.0f;  // the program runs where instanceRandom[lane] < below
    float near = 0.0f;   // ...and at least this far from the camera (metres)
    float far = 0.0f;    // ...and nearer than this (0 = no limit)
    [[nodiscard]] bool active() const { return lane >= 0 || near > 0.0f || far > 0.0f; }
    [[nodiscard]] bool admits(const glm::vec4& instanceRandom, float cameraDistance) const {
        if (lane >= 0 && !(instanceRandom[static_cast<glm::length_t>(lane)] < below)) {
            return false;
        }
        return cameraDistance >= near && (far <= 0.0f || cameraDistance < far);
    }
};

// ADR-3150: a program's relief -- up to two colour texture ops whose alpha is a height (white high), height-blended by a
// slope mask, as a terrain's generated ground blends rock into ground. The lit shader marches the view ray into this
// relief (the top projection only) before the program's texture reads, so every map is read where the ray met it. The
// program's own ops compute the same blend for its colours (MaterialOpKind::HeightBlend); this is what the march reads.
// Generated programs only (not part of the material file format).
struct MaterialRelief {
    int groundOp = -1;          // index in `ops` of the ground's colour texture op, whose alpha is its height (-1: flat, 0.5)
    int rockOp = -1;            // the rock's
    bool rock = false;          // there is a rock layer (blended over the ground); false: the ground's relief alone
    float groundDepth = 0.0f;   // metres from white to black
    float rockDepth = 0.0f;
    glm::vec2 slope{0.28f, 0.5f}; // the slope (uv.y) range over which ground gives way to rock
    float cover = 0.0f;         // the rock mask's floor: cover + (1 - cover) x smoothstep(slope)
    float softness = 0.15f;     // heightBlendWeight's range
    [[nodiscard]] bool active() const { return groundOp >= 0 || rockOp >= 0; }
    [[nodiscard]] float maxDepth() const {
        return std::max(groundOp >= 0 ? groundDepth : 0.0f, rockOp >= 0 ? rockDepth : 0.0f);
    }
    [[nodiscard]] bool operator==(const MaterialRelief&) const = default;
};

struct MaterialProgram {
    std::string name = "material";
    std::vector<MaterialOp> ops;
    std::vector<MaterialLayer> layers;
    std::vector<MaterialTexture> textures; // ADR-1642: the images its texture ops name
    int baseColorRegister = -1;
    int metallicRegister = -1;
    int roughnessRegister = -1;
    int emissionRegister = -1;
    float emissionIntensity = 1.0f;
    int opacityRegister = -1;
    int normalRegister = -1;    // tangent-space normal perturbation (ADR-036)
    int occlusionRegister = -1; // multiplies the material's occlusion
    int heightRegister = -1;    // the surface height the layers blend against
    MaterialGate gate;
    MaterialRelief relief;      // ADR-3150
    [[nodiscard]] int totalOpCount() const; // base + every enabled layer
    // ADR-904: the two facts the shader needs to apply an instance's emission variation exactly
    // once. `writesEmission`: the base or an enabled layer names an emission register, so the
    // program's emission replaces the material's (ADR-179). `emissionReadsInstance`: an emission the
    // program writes depends -- through the ops' data flow, not merely somewhere in the program -- on
    // the `instanceEmissive` or `materialEmission` input, which means the program has applied the
    // instance's variation itself and the engine must not apply it again. A program that writes
    // emission without reading either has the variation applied for it, after it, as a rotation of
    // the displayed hue and a gain.
    [[nodiscard]] bool writesEmission() const;
    // ADR-1673: the program can be drawn by the unlit fast path -- it reads none of the screen-space inputs
    // (curvature, cavity, occlusion, footprint and the rest, which need derivatives or the AO buffer), uses only
    // plain arithmetic, noise and ramp ops (no textures, fields or tangent-frame ops), has no layers, and writes no
    // normal, occlusion or height. Conservative: anything not on the list is not eligible.
    [[nodiscard]] bool unlitFastEligible() const;
    // ADR-1590: the base names an opacity register (layers have none), so the program can cut a masked surface. A
    // program that does not leaves the material's own opacity, and a depth-only draw need not run it.
    [[nodiscard]] bool writesOpacity() const;
    [[nodiscard]] bool emissionReadsInstance() const;
    // ADR-1023: an emission the program writes depends, through the same data flow, on the
    // `materialEmission` input alone -- the material's own emissive colour x intensity. Such a program
    // shapes the material's emission (a rim, a vein mask, a tip) rather than replacing it, so a route
    // into the material's `emissive` or `emissiveColor` still reaches the screen. (`instanceEmissive`
    // does not count: it is the instance's variation, a ratio against the material's colour.)
    [[nodiscard]] bool emissionReadsMaterial() const;
    [[nodiscard]] Result<void> validate() const;
    [[nodiscard]] std::uint64_t structuralHash() const;
    // ADR-1642: the texture a texture op names, or null.
    [[nodiscard]] const MaterialTexture* textureNamed(std::string_view textureName) const;
    [[nodiscard]] nlohmann::json toJson() const;
    static Result<MaterialProgram> fromJson(const nlohmann::json& j);
    // Loads a program from a standalone `.material.json` file (the same object `fromJson` takes),
    // so a library material can be shared between scenes instead of pasted into each of them.
    static Result<MaterialProgram> loadFile(const std::filesystem::path& path);
};

// ADR-1590: whether a depth-only draw (the depth prepass, the shadow views) runs a surface's material program. Only a
// masked surface's cutout reads it (ADR-1371), and only a program that writes opacity can move the cutout; any other
// program leaves the material's opacity, so the depth draw skips it and the normal it would have needed.
[[nodiscard]] inline bool depthDrawRunsProgram(bool masked, const MaterialProgram* program) {
    return masked && program != nullptr && program->writesOpacity();
}

// CPU evaluation context/results for tests and tools.
struct MaterialContext {
    glm::vec3 worldPosition{0.0f};
    glm::vec3 localPosition{0.0f};
    glm::vec3 normal{0.0f, 1.0f, 0.0f};
    glm::vec2 uv{0.0f};
    float objectId = 0.0f;
    float instanceIndex = 0.0f;
    float instanceId = 0.0f;
    glm::vec4 instanceRandom{0.0f};
    glm::vec4 instanceColor{1.0f};
    glm::vec4 instanceEmissive{0.0f};
    // ADR-1995: a "tiles" record's contour side dimming (position.w): side i (+x, -x, +z, -z) in 63rds x 64^i, 0 = full
    // strength (scene::tilePackedSides). The tileContour op draws each flagged side that much weaker.
    float tileSides = 0.0f;
    float time = 0.0f;
    glm::vec4 audio{0.0f};
    glm::vec4 audioBands{0.0f};
    glm::vec4 beat{0.0f};
    glm::vec3 viewDirection{0.0f, 0.0f, 1.0f};
    float depth = 0.0f;
    // ADR-036 geometric inputs. The shader derives curvature, cavity, normal variance and the
    // footprint from screen-space derivatives and reads `occlusion` from the GTAO target; the CPU
    // reference takes them as given, so both sides evaluate the same numbers.
    float curvature = 0.0f;       // signed, 1/metre; positive convex, negative concave
    float cavity = 0.0f;          // 0..1 concavity at the current screen footprint
    float occlusion = 1.0f;       // ambient visibility, 1 = unoccluded
    float height = 0.0f;          // running surface height (the base's height output, for layers)
    float normalVariance = 0.0f;  // 0.5 (|dN/dx|^2 + |dN/dy|^2)
    float footprint = 0.0f;       // world units covered by one pixel
    // ADR-1976: local units per pixel along the local x and z axes (fwidth of the local position); 0 = unknown.
    glm::vec2 localFootprint{0.0f};
    float materialId = 0.0f;
    // ADR-904: the material's emission with the instance's variation applied (rgb), w = 1.
    glm::vec4 materialEmission{0.0f};
    glm::vec4 tileGlow{1.0f}; // ADR-1963
    glm::vec4 landingGlow{0.0f}; // ADR-1960
    glm::vec4 keyLightDirection{0.0f, 1.0f, 0.0f, 0.0f}; // ADR-1967
    glm::vec4 keyLightColor{0.0f};
    glm::vec4 skyAmbient{0.0f};
    // Field samples by name are resolved through this callback (null = zeros).
    const struct MaterialFieldSampler* fields = nullptr;
    // ADR-1642: the first two columns of the tangent frame the shader applies a program's tangent-space normal in (the
    // third is `normal`); the texture-normal op answers in it. Zero (the default) is no frame: that op returns (0,0,1).
    glm::vec3 tangent{0.0f};
    glm::vec3 bitangent{0.0f};
    // ADR-1642: the images texture ops read (null = an unresolved texture: colour 1, normal flat).
    const struct MaterialTextureSampler* textures = nullptr;
};
struct MaterialFieldSampler {
    virtual ~MaterialFieldSampler() = default;
    [[nodiscard]] virtual glm::vec4 sample(std::string_view field, const glm::vec3& worldPosition) const = 0;
};
// ADR-1642: the CPU reference's texture lookup. `sample` is level 0, bilinear, repeating, an sRGB image decoded to
// linear (the GPU reads mip `lod`; with a zero footprint that is level 0 too, which is what parity compares). nullopt =
// the texture is not loaded.
struct MaterialTextureSampler {
    virtual ~MaterialTextureSampler() = default;
    [[nodiscard]] virtual std::optional<glm::vec4> sample(const MaterialTexture& texture, const glm::vec2& uv) const = 0;
};
struct MaterialResult {
    glm::vec3 baseColor{1.0f};
    float metallic = 0.0f;
    float roughness = 0.5f;
    glm::vec3 emission{0.0f};
    float opacity = 1.0f;
    glm::vec3 normal{0.0f, 0.0f, 1.0f}; // tangent space; (0, 0, 1) = unperturbed
    float occlusion = 1.0f;
    float height = 0.0f;
    std::array<glm::vec4, kMaterialRegisters> registers{};
};

// Height-aware layer blending (ADR-036): the weight of a layer of height `layerHeight` and mask
// `mask` over a surface of height `baseHeight`, with a transition of width `range`.
//   a1 = baseHeight + (1 - mask), a2 = layerHeight + mask, m = max(a1, a2) - max(range, 1e-4)
//   t  = max(a2 - m, 0) / (max(a1 - m, 0) + max(a2 - m, 0))
// mask 0 gives 0 and mask 1 gives 1; between them the layer sits wherever the base is low.
[[nodiscard]] float heightBlendWeight(float baseHeight, float layerHeight, float mask, float range);

// Triplanar blend weights from a normal: |n|^sharpness, normalised to sum 1. Even in n, so a
// normal flip leaves them unchanged.
[[nodiscard]] glm::vec3 triplanarWeights(const glm::vec3& normal, float sharpness);

// Reoriented normal mapping (Barre-Brisebois & Hill 2012): detail `d` applied over base `b`.
[[nodiscard]] glm::vec3 reorientNormal(const glm::vec3& base, const glm::vec3& detail);

// Evaluates the program starting from `base` values (the material's own).
[[nodiscard]] MaterialResult evaluateMaterialProgram(const MaterialProgram& program, const MaterialContext& ctx,
                                                     const MaterialResult& base);

// GPU packing (see shaders/material.wgsl): a 160-byte header (ADR-3150; ADR-1642 112, before it 96), kMaxMaterialLayers 64-byte layer
// records and kMaxMaterialOps 112-byte ops.
struct alignas(16) MaterialOpGpu {
    std::uint32_t kind;
    std::uint32_t input;
    std::uint32_t seed;
    std::int32_t fieldSlot;
    glm::ivec4 registers;        // dst, srcA, srcB, srcC
    float value;                 // the scalar `f`
    std::int32_t fieldOrdinal;   // Field op: which of MaterialProgramGpu::fieldSlots, -1 = none
    float pad0;
    float pad1;
    glm::vec4 constant;
    glm::vec4 constant2;
    glm::vec4 constant3;
    glm::vec4 constant4;
};
static_assert(sizeof(MaterialOpGpu) == 112);
struct alignas(16) MaterialLayerGpu {
    glm::ivec4 outputs;          // baseColor, metallic, roughness, emission registers
    glm::ivec4 aux;              // normal, occlusion, mask, height registers
    glm::ivec4 range;            // firstOp, opCount, 0, 0
    glm::vec4 params;            // emissionIntensity, blendRange, 0, 0
};
static_assert(sizeof(MaterialLayerGpu) == 64);
struct alignas(16) MaterialProgramGpu {
    glm::ivec4 outputs;          // baseColor, metallic, roughness, emission registers
    glm::ivec4 opacityCountPad;  // opacity register, base op count, layer count, 0
    glm::vec4 emissionIntensityPad;
    glm::ivec4 aux;              // normal, occlusion, height registers, total op count
    glm::ivec4 fieldSlots;       // FieldBlock slot of each distinct field the program names, -1 = unused
    // ADR-904: x = kMaterialWritesEmission | kMaterialEmissionReadsInstance, yzw = 0. The header had
    // no lane to spare (the gate took the last ones), so the header grew by one vec4.
    glm::ivec4 flags;
    // ADR-1642: the op index of each texture op (-1 = none), sampled before the loop into fields slot 4 + k. A texture
    // op's MaterialOpGpu: fieldSlot = its layer in the array, input = 0 (the sRGB array) or 1 (the linear array),
    // fieldOrdinal = 4 + k.
    glm::ivec4 textureOps;
    // ADR-3150 (MaterialRelief): x, y = the packed op index of the ground's and the rock's height-carrying colour op
    // (-1 = that layer is flat), z = 1 when there is a rock layer, w = 1 when the program has a relief at all.
    // reliefDepth = (ground depth, rock depth, cover, softness); reliefSlope = (slope low, slope high, 0, 0).
    glm::ivec4 relief;
    glm::vec4 reliefDepth;
    glm::vec4 reliefSlope;
    std::array<MaterialLayerGpu, kMaxMaterialLayers> layers;
    std::array<MaterialOpGpu, kMaxMaterialOps> ops;
};
static_assert(sizeof(MaterialProgramGpu) == 160 + 64 * kMaxMaterialLayers + 112 * kMaxMaterialOps);
static_assert(kMaxMaterialTextureOps == 4); // textureOps is one ivec4
// The bits of `MaterialProgramGpu::flags.x` (MaterialProgram::writesEmission/emissionReadsInstance).
inline constexpr std::int32_t kMaterialWritesEmission = 1;
inline constexpr std::int32_t kMaterialEmissionReadsInstance = 2;
static_assert(kMaxMaterialFields == 4); // fieldSlots is one ivec4
// `fieldSlotOf` maps a field name to a GPU slot (-1 when unknown).
// ADR-1642: `textureLayerOf` maps a program texture to its layer in the renderer's array of its colour space (-1 = not
// loaded; an empty function = none is).
using MaterialTextureLayerFn = std::function<int(const MaterialTexture&)>;
template <typename SlotFn>
MaterialProgramGpu packMaterialProgram(const MaterialProgram& program, SlotFn&& fieldSlotOf,
                                       const MaterialTextureLayerFn& textureLayerOf = {});
MaterialProgramGpu packMaterialProgramWithSlots(const MaterialProgram& program, const std::vector<std::pair<std::string, int>>& slots,
                                                const MaterialTextureLayerFn& textureLayerOf = {});

template <typename SlotFn>
MaterialProgramGpu packMaterialProgram(const MaterialProgram& program, SlotFn&& fieldSlotOf,
                                       const MaterialTextureLayerFn& textureLayerOf) {
    std::vector<std::pair<std::string, int>> slots;
    const auto collect = [&slots, &fieldSlotOf](const std::vector<MaterialOp>& ops) {
        for (const MaterialOp& op : ops) {
            if (op.kind == MaterialOpKind::Field) {
                slots.emplace_back(op.field, fieldSlotOf(op.field));
            }
        }
    };
    collect(program.ops);
    for (const MaterialLayer& layer : program.layers) {
        collect(layer.ops);
    }
    return packMaterialProgramWithSlots(program, slots, textureLayerOf);
}

} // namespace avgen::scene
