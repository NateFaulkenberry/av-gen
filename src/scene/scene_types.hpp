#pragma once

// Scene value types (transforms, cameras, textures, materials, meshes, entities, lights,
// environment) shared by scene.hpp and the procedural geometry header (ADR-023).

// Scene data model (milestone 0.2): plain structs, no ECS (architecture-options §9). Nothing
// outside scene/ iterates entities directly; the renderer receives a const Scene&.
// Conventions: right-handed, +Y up, metres, glTF 2.0 semantics (ADR-005): metallic-roughness
// materials, punctual lights that shine down -Z, cameras that look down -Z.


#include "core/wind.hpp"
#include "scene/importance.hpp"
#include "scene/tile_dynamics.hpp"
#include "scene/volumetric_light.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::scene {

struct Transform {
    glm::vec3 position{0.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 scale{1.0f};
    [[nodiscard]] glm::mat4 matrix() const;
    // Decomposes an affine matrix (translation * rotation * scale). Shear is discarded.
    static Transform fromMatrix(const glm::mat4& m);
    [[nodiscard]] bool operator==(const Transform&) const = default;
};

// Exposure (ADR-037): manual photographic settings, or metering the previous frame's luminance.
// The maths lives in scene/camera.hpp; the chain applies the resulting scale before bloom
// (ADR-039). Scene-linear values in this engine are not calibrated in nits, so the applied scale
// is the photographic one *relative to* `referenceEv100`: at the default aperture, shutter and ISO
// the scale is exactly 1 and every scene authored before ADR-037 renders unchanged, while one
// stop of aperture, shutter or ISO is still one stop.
struct ExposureSettings {
    enum class Mode : std::uint8_t { Manual, Automatic };
    Mode mode = Mode::Manual;
    float aperture = 5.6f;        // f-number
    float shutterSeconds = 1.0f / 50.0f;
    float iso = 400.0f;
    float compensation = 0.0f;    // EV offset applied in both modes (positive = brighter)
    float minEv = -4.0f;          // automatic clamp
    float maxEv = 16.0f;
    float speedUp = 3.0f;         // EV per second when the image brightens
    float speedDown = 1.0f;       // EV per second when it darkens
    float meterCenterWeight = 0.6f; // 0 = flat average, 1 = strongly centre-weighted
    // EV100 at which the applied scale is 1: EV100(f/5.6, 1/50 s, ISO 400) = 8.61471.
    float referenceEv100 = 8.614710f;
};

// A physical lens (ADR-037). Field of view comes from `focalLength` and `sensorHeight` unless
// `useExplicitFov` is set, so existing scenes that only set `fovYRadians` keep working.
struct LensSettings {
    float focalLength = 35.0f;    // mm
    float sensorWidth = 36.0f;    // mm (full frame)
    float sensorHeight = 24.0f;
    float aperture = 5.6f;        // f-number, drives the circle of confusion
    float focusDistance = 8.0f;   // metres
    float shutterAngle = 180.0f;  // degrees; motion blur length
    bool useExplicitFov = true;   // scenes authored before the lens existed
    [[nodiscard]] float fovYRadians() const;      // 2 atan(sensorHeight / (2 focalLength))
    // Diameter of the blur circle a point at `distance` metres projects onto the sensor, in
    // millimetres: c = f^2 |d - s| / (N d (s - f)) with d and s in the same units (Potmesil and
    // Chakravarty 1981; PBRT 3rd ed. 6.2.3). Zero at the focus distance, bounded behind it.
    [[nodiscard]] float circleOfConfusion(float distance) const;
    // The same circle expressed in pixels of an image `imageHeight` pixels tall.
    [[nodiscard]] float circleOfConfusionPixels(float distance, float imageHeight) const;
    // Horizontal field of view, from `sensorWidth`; the vertical one is what the projection uses.
    [[nodiscard]] float fovXRadians() const;
};

struct Camera {
    std::string name;
    glm::vec3 position{0.0f, 1.6f, 6.0f};
    glm::vec3 target{0.0f, 0.6f, 0.0f};
    glm::vec3 up{0.0f, 1.0f, 0.0f};
    float fovYRadians = 0.87f; // ~50 degrees; used when lens.useExplicitFov
    float nearPlane = 0.1f;
    float farPlane = 200.0f;
    LensSettings lens;
    ExposureSettings exposure;
    // ADR-912: changes whenever this frame's picture does not continue the previous frame's -- a
    // hard cut to another camera, or a keyed jump -- and the renderer drops its motion history when
    // it sees a new value (the previous view-projection and models, the temporal rings), so a new
    // shot's first frame is drawn as a first frame: no motion blur, no smear from the old camera.
    // Its value means nothing; only a change does.
    std::uint32_t cutSerial = 0;
    [[nodiscard]] glm::mat4 view() const;
    [[nodiscard]] glm::mat4 projection(float aspect) const; // depth 0..1 (WebGPU/Metal)
    [[nodiscard]] float effectiveFovY() const; // lens or explicit, per lens.useExplicitFov
};

// ---- textures ------------------------------------------------------------------------------

enum class TextureFormat : std::uint8_t { Rgba8Unorm, Rgba8Srgb, Rgba32Float };

// CPU-side image. Rgba8*: 4 bytes per pixel; Rgba32Float: 16 bytes per pixel. Row-major, top-left.
struct TextureData {
    std::string name;
    // ADR-2110: the resolved file an image came from (a glTF image by URI), empty for embedded or generated data. Two
    // assets naming the same file share one texture in a flattened scene (`TextureSharing`).
    std::string source;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    TextureFormat format = TextureFormat::Rgba8Unorm;
    std::vector<std::uint8_t> data;
    [[nodiscard]] std::size_t bytesPerPixel() const { return format == TextureFormat::Rgba32Float ? 16 : 4; }
    [[nodiscard]] bool valid() const;
    [[nodiscard]] bool isHdr() const { return format == TextureFormat::Rgba32Float; }
};

// ---- picking identity (ADR-030's identifier target) ---------------------------------------------
//
// The identifier target is one R32Uint: the low 16 bits an object id, the high 16 a material id.
// Three renderers write into that one object id and each of them numbers from zero -- the scene
// renderer by entity, the procedural renderer by procedural, the SDF renderer by SDF object. So the
// number alone cannot say what it counts, and a click on a scattered tree used to be resolved as
// though it were an entity index: it selected whichever node happened to own that entity, or
// nothing. In a scatter world, where almost everything is procedural, almost every click was wrong.
//
// So the id carries a two-bit tag saying which numbering it belongs to. Two bits because there are
// three writers, not two -- a one-bit tag would have left the SDFs still colliding with somebody.
//
// That leaves 14 bits, so 16,383 of each. For scale: Glowmere flattens to 278 entities and 30
// procedurals, and its 150,000 instances are instances *of* procedurals, not procedurals. `packPickId`
// saturates rather than wrapping, because an id that wraps selects a real and entirely unrelated
// object, which is worse than one that selects nothing.
enum class PickSpace : std::uint32_t {
    Entity = 0,     // scene_.entities, resolved by Composition::nodeForEntity
    Procedural = 1, // scene_.procedurals, resolved by Composition::nodeForProcedural
    Sdf = 2,        // scene_.sdfs; no node resolver yet, so a click on one selects nothing
};

inline constexpr std::uint32_t kPickIndexBits = 14;
inline constexpr std::uint32_t kPickIndexMask = (1u << kPickIndexBits) - 1u;
inline constexpr std::uint32_t kPickMaxIndex = kPickIndexMask;

[[nodiscard]] inline constexpr std::uint32_t packPickId(PickSpace space, std::size_t index) {
    const auto clamped = static_cast<std::uint32_t>(index < kPickMaxIndex ? index : kPickMaxIndex);
    return (static_cast<std::uint32_t>(space) << kPickIndexBits) | clamped;
}
[[nodiscard]] inline constexpr PickSpace pickSpaceOf(std::uint32_t id) {
    return static_cast<PickSpace>((id >> kPickIndexBits) & 0x3u);
}
[[nodiscard]] inline constexpr std::uint32_t pickIndexOf(std::uint32_t id) {
    return id & kPickIndexMask;
}

using TextureId = std::uint32_t;
constexpr TextureId kInvalidTexture = 0xFFFFFFFFu;

enum class WrapMode : std::uint8_t { Repeat, Clamp, Mirror };

struct TextureRef {
    TextureId texture = kInvalidTexture;
    std::uint32_t uvSet = 0; // always 0: the vertex's one UV (the glTF loader reads the material's set into it, ADR-2177)
    WrapMode wrapU = WrapMode::Repeat;
    WrapMode wrapV = WrapMode::Repeat;
    bool linearFilter = true;
    [[nodiscard]] bool valid() const { return texture != kInvalidTexture; }
};

// ---- materials -----------------------------------------------------------------------------

enum class AlphaMode : std::uint8_t { Opaque, Mask, Blend };

// What kind of surface this material is (ADR-256), as the thing that built it knew.
//
// **This is not a Quality Lab concept and it is not inferred.** A material id is an index; the
// identifier AOV carries an index; and no consumer downstream of a generator can recover "this is
// grass" from either. The class is set at the one point in the pipeline where it is known for
// free -- the terrain builder knows the ground is ground, the ecology's scatter layers carry the
// asset library's own category -- and travels with the material from there.
//
// ⚠ **A taxonomy already exists**: `assets::AssetCategory` (Flora, Fungi, Rock, Crystal, Creature,
// Structure, Terrain, Water, Architectural, Organic, ...). This enum is deliberately a coarser
// *rendering-side* view of the same fact rather than a second opinion about it -- `scene/` sits
// under `assets/` in the dependency order, and the asset library's categories describe a file
// while these describe a surface in a frame. Where both exist the mapping is one-way and lives in
// the generator, so the two can never be independently authored and disagree.
//
// `Unclassified` is the default and means "nobody said", never "none of the above": a metric gated
// on a class must report how much of the frame it covered and must not treat the unclassified
// remainder as background.
enum class SurfaceClass : std::uint8_t {
    Unclassified = 0,
    Vegetation,
    Terrain,
    Water,
    Rock,
    Architecture,
    Character,
    Effect,
};
[[nodiscard]] const char* surfaceClassName(SurfaceClass c);
[[nodiscard]] std::optional<SurfaceClass> surfaceClassFromName(std::string_view name);

// ADR-1071: cel ("toon") lighting for one material. `bands == 0` (the default) is off, and a material
// that keeps it shades exactly as it did before this existed. Otherwise each light's N.L (times its
// shadow) is cut into `bands` lit tones above a shadow tone, every edge `softness` wide; the shadow
// tone is the albedo times `shadowColor` times `ambient`; a Fresnel rim and a hard highlight are
// optional. Packed into ObjectUniforms::toon0..2 by rendering/toon_pack.hpp; the parameters and the
// file block are scene/toon_shading.hpp.
struct ToonShading {
    float bands = 0.0f;         // lit tones above the shadow tone (0 = off; rounded by the shader)
    float softness = 0.02f;     // width of every band edge, in N.L (0.001 = a hard cut)
    float terminator = 0.0f;    // the N.L where the shadow side begins (-1 .. 1)
    glm::vec3 shadowColor{0.45f, 0.4f, 0.7f}; // hue of the shadow side, times the albedo
    float ambient = 0.3f;       // ambient floor: brightness of the shadow side (0 = black)
    float rimWidth = 0.0f;      // Fresnel rim, as a share of a round object's radius (0 = off)
    glm::vec3 rimColor{1.0f, 1.0f, 1.0f};
    float rimIntensity = 1.0f;
    float specular = 0.0f;      // hard highlight strength (0 = off)
    float specularSize = 0.08f; // highlight size (0 = a point, 1 = the whole lit side)
    [[nodiscard]] bool enabled() const { return bands >= 0.5f; }
};

// ADR-1073: a surface's edges drawn as lines; the settings, file block and parameters are documented in
// scene/wire_lines.hpp.
struct WireLines {
    float mode = 0.0f;       // 0 off, 1 feature edges (boundary + crease), 2 every triangle edge (rounded)
    float crease = 30.0f;    // degrees: feature edges are where faces meet at more than this
    glm::vec3 color{0.2f, 1.0f, 0.9f};
    float intensity = 2.0f;  // multiplies the colour (scene-linear; > 1 glows)
    float opacity = 1.0f;    // 0..1
    float width = 1.5f;      // pixels at 1080 lines
    float fill = 1.0f;       // >= 0.5: the surface draws as well; < 0.5: lines only
    float occlude = 1.0f;    // >= 0.5: lines are hidden by surfaces; < 0.5: drawn through everything
    [[nodiscard]] int modeIndex() const { return mode < 0.5f ? 0 : (mode < 1.5f ? 1 : 2); }
    [[nodiscard]] bool enabled() const { return modeIndex() != 0 && opacity > 0.0f; }
    // The surface is skipped only while there are lines to show instead of it.
    [[nodiscard]] bool hidesSurface() const { return modeIndex() != 0 && fill < 0.5f; }
};

// ADR-1143: thin-film interference on the specular layer -- an oxide or coating `thickness`
// nanometres thick, of refractive index `ior`, over the surface. Off at thickness 0 (the default). The
// file block, the parameters and the shading are documented in scene/material_optics.hpp.
struct ThinFilm {
    float thickness = 0.0f; // nm (0 = off)
    float ior = 2.4f;       // the film's refractive index (iron oxide is about 2.4)
    [[nodiscard]] bool enabled() const { return thickness > 0.0f; }
};

// ADR-1143: anisotropic GGX -- the highlight stretched along a tangent (strength > 0) or across it
// (< 0). Off at strength 0 (the default). `rotation` turns the tangent about the normal, in radians.
struct Anisotropy {
    float strength = 0.0f; // -1..1 (0 = off)
    float rotation = 0.0f; // radians
    [[nodiscard]] bool enabled() const { return strength != 0.0f; }
};

// ADR-1603: screen-space refraction. A refractive procedural surface is drawn after the shared refraction copy (the lit
// opaque frame, ADR-1286's copy generalised) and shows what is behind it, offset along its view-space normal and
// absorbed per channel over the path through it (the linear depth behind minus its own, at most `thickness` metres).
// Off at strength 0 (the default). Where the live ladder turns refraction off (Low and Emergency) the surface draws
// as the opaque material it is authored as, so its identity -- its colour, its emission -- is the fallback.
struct Refraction {
    float strength = 0.0f;               // screen-space offset per unit of view-space normal, in UV (0 = off)
    float opacity = 0.15f;               // the share of the surface's own shaded colour over what it transmits
    float thickness = 2.0f;              // metres: the longest path the absorption is applied over
    glm::vec3 absorption{0.0f};          // per metre, per channel (0 = clear)
    // ADR-1640: chromatic dispersion. The copy is read across a spectrum (650 to 450 nm, Cauchy-weighted about 550 nm:
    // red reads least far, blue most), the two ends this fraction of the offset apart. 0 (the default) is the single
    // read; the live ladder takes it away from Medium (QualitySettings::refractionDispersion).
    float dispersion = 0.0f;
    // ADR-1819: an imported glass's KHR_materials_transmission factor (0 = the ADR-1603 surface). Above 0 the surface's
    // diffuse gives way to what it transmits, tinted by its base colour, and its specular stays on top, and the glass
    // follows glTF rather than `strength`: thin-walled (thickness 0, no KHR_materials_volume) it sees straight through;
    // with a volume it bends the view by `ior` across `thickness` (Filament's solid-sphere model, ADR-1819).
    float transmission = 0.0f;
    float ior = 1.5f; // ADR-1819: the glass's index of refraction (read only while transmission > 0)
    // The author asked for it (a strength or a transmission), whatever its opacity this frame.
    [[nodiscard]] bool authored() const { return strength > 0.0f || transmission > 0.0f; }
    // ADR-1996: it draws in the refraction phase. A surface at opacity 1 shows only its own shaded colour
    // (refractSurface's mix is exactly `shaded`), so it draws in the opaque pass instead -- the slab path included --
    // and an opacity keyed to 1 costs what an opaque material does.
    [[nodiscard]] bool enabled() const { return transmission > 0.0f || (strength > 0.0f && opacity < 1.0f); }
};

// ADR-1152: a guilloche engraving -- line fields cut into the surface, after THE ASTRAL FORGE prototype's
// engraving (prototypes/astral-forge/shaders/latent.wgsl engraveUV, surface.wgsl grooveFamily). Each
// layer is one family of lines in object space:
//   Rosette: rings about `center` (u = the angle about the local z axis, v = the radius), `petals`
//            waves per turn; cut in the annulus [inner, outer], polished inside `inner`;
//   Contour: shells about `center` (u = the angle in xy, v = the 3-D distance), `petals` waves per turn;
//   Engine:  engine-turned waves: lines across `axis` (v = the distance along it), one wave per line.
// The lines are drawn in four octaves (frequency x 4 each), faded by their footprint in pixels, as
// V-grooves that tilt the normal; the strongest groove's direction is the anisotropy tangent, and the
// grooves diffract the reflection-only bands (ADR-1151). Drawn by SDF objects (the raymarch's engraved
// pipeline variant); scene/material_engraving.hpp has the file block.
enum class EngravingFamily : std::uint8_t { Rosette = 0, Contour = 1, Engine = 2 };
struct EngravingLayer {
    EngravingFamily family = EngravingFamily::Rosette;
    glm::vec3 center{0.0f};             // Rosette, Contour: the pattern's centre (object space)
    glm::vec3 axis{0.94f, 0.30f, 0.17f}; // Engine: the direction the lines advance along
    float petals = 12.0f;               // Rosette, Contour: waves per turn
    float frequency = 10.0f;            // lines per object-space unit (octave 0)
    float weight = 1.0f;                // 0..1: how much of the layer is cut
    float depth = -1.0f;                // the groove's slope; < 0 = the engraving's `depth`
    float inner = 0.15f;                // Rosette: the polished centre's radius
    float outer = 0.8f;                 // Rosette: the cut annulus's outer radius
};
inline constexpr int kMaxEngravingLayers = 6;
struct Engraving {
    float depth = 0.3f;     // the default groove slope (normal tilt per unit of groove)
    float crawl = 0.0f;     // radians (rosette, contour) or line widths (engine) the pattern drifts per second
    float grating = 0.0f;   // the grooves' diffraction of the bands (0 = none)
    float spacing = 1600.0f; // the grating's line spacing in nm
    float panels = 0.0f;    // > 0: contour layers are cut in noise panels of this frequency, engine layers between them
    std::vector<EngravingLayer> layers; // empty = no engraving (the default)
    [[nodiscard]] bool enabled() const { return !layers.empty(); }
};

// ADR-1149: per-region temper and polish, after THE ASTRAL FORGE prototype's featureWeight (latent.wgsl) and its
// use in surface.wgsl: near authored feature points (an eye, a mouth) the temper film is thicker and the metal
// polished. fw = max_k weight_k exp(-sharpness_k |(q - center_k) scale_k|^2) at the engraving's domain point q
// (ADR-1154); the film gains `film` nm times fw plus `filmNoise` nm times a value noise of q * noiseScale, and the
// roughness is multiplied by 1 - polish fw. Drawn by SDF objects (the engraved pipeline variant).
struct SurfaceRegion {
    glm::vec3 center{0.0f};
    glm::vec3 scale{1.0f};   // per-axis weights of the distance (an anisotropic falloff)
    float sharpness = 4.0f;  // exp(-sharpness d^2): 4 is the prototype's eyes, 3 its mouth
    float weight = 1.0f;     // 0..1
};
inline constexpr int kMaxSurfaceRegions = 4;
struct SurfaceRegions {
    float film = 0.0f;       // nm of film added at full weight
    float filmNoise = 0.0f;  // nm of film varied by a value noise everywhere (the prototype's 90 tn)
    float noiseScale = 0.9f; // that noise's frequency
    float polish = 0.0f;     // 0..1: roughness x (1 - polish fw)
    std::vector<SurfaceRegion> points;
    [[nodiscard]] bool enabled() const { return !points.empty() || filmNoise > 0.0f; }
};

// glTF metallic-roughness material. Textures multiply the factors.
// ADR-3147: a height map's depth (metres from its white to its black) when the scene names a map and no depth, and the
// most it may be. Parallax is a picture of grooves and pebbles; anything deeper is the mesh's own shape.
inline constexpr float kDefaultHeightDepth = 0.02f;
inline constexpr float kMaxHeightDepth = 0.5f;

struct Material {
    glm::vec3 baseColor{0.75f, 0.2f, 0.9f};
    float opacity = 1.0f;
    glm::vec3 emissiveColor{0.9f, 0.45f, 1.0f};
    float emissiveIntensity = 0.0f; // emissive factor * KHR_materials_emissive_strength
    float roughness = 0.35f;
    float metallic = 0.0f;
    float normalScale = 1.0f;
    float occlusionStrength = 1.0f;
    AlphaMode alphaMode = AlphaMode::Opaque;
    float alphaCutoff = 0.5f;
    bool doubleSided = false;
    bool unlit = false;
    // ADR-256. Defaulted, so every existing material, every glTF import and every hand-written
    // scene file is unchanged and every serialisation round-trips byte-identically: nothing reads
    // this except the AOV manifest, and nothing writes it except a generator that knows.
    SurfaceClass surfaceClass = SurfaceClass::Unclassified;
    std::string program;                 // procedural material program name (ADR-030; empty = none)
    TextureRef baseColorTexture;         // sRGB, rgb * baseColor, a * opacity
    TextureRef metallicRoughnessTexture; // linear, g = roughness, b = metallic
    TextureRef normalTexture;            // linear, tangent space
    TextureRef emissiveTexture;          // sRGB
    TextureRef occlusionTexture;         // linear, r
    // ADR-3147: a height map (linear, r; white high, black low) and how deep its black sits below its white, in metres.
    // A depth above 0 with a valid texture is parallax occlusion mapping on an opaque mesh with UVs; 0 is off.
    TextureRef heightTexture;
    float heightDepth = 0.0f;
    ToonShading toon;                    // ADR-1071: cel lighting (off by default)
    WireLines wire;                      // ADR-1073: edges drawn as lines (off by default)
    ThinFilm thinFilm;                   // ADR-1143: interference colour (off by default)
    Anisotropy anisotropy;               // ADR-1143: stretched highlight (off by default)
    Refraction refraction;               // ADR-1603: screen-space refraction (off by default)
    Engraving engraving;                 // ADR-1152: guilloche line fields (off by default; SDF objects)
    SurfaceRegions regions;              // ADR-1149: per-region temper and polish (off by default; SDF objects)
};

// ---- geometry ------------------------------------------------------------------------------

struct Vertex {
    glm::vec3 position;
    glm::vec3 normal;
    glm::vec2 uv;
};

// One vertex's skin influences (ADR-086): four joint indices into a Skeleton's palette and the
// weights they carry. Kept in a second array beside the vertices rather than inside Vertex so a
// static mesh costs nothing for skinning it will never do -- a terrain chunk's vertex stays 32
// bytes, and the skinned pipeline reads this as a second vertex buffer.
struct SkinInfluence {
    std::uint16_t joints[4] = {0, 0, 0, 0};
    glm::vec4 weights{0.0f}; // normalised on import; sums to 1
};

// Morph targets (glTF blend shapes): per target, a position and a normal offset for every vertex of the mesh. The
// drawn vertex is `rest + sum(w_t * delta_t)` (the normal renormalised), in the mesh's own (bind) space, before any
// skinning. The weights are not the mesh's: they are a pose's (`Pose::weights`), found through the entity's morph slot,
// so one mesh shared by two entities can morph differently in each.
struct MorphTargets {
    std::uint32_t count = 0;              // targets
    std::vector<glm::vec3> positions;     // count x vertices, target-major
    std::vector<glm::vec3> normals;       // count x vertices, target-major
    std::vector<std::string> names;       // count, or empty when the file names none
    std::vector<float> reach;             // count: each target's longest position offset (the cull box grows by it)
    [[nodiscard]] bool empty() const { return count == 0; }
    [[nodiscard]] bool valid(std::size_t vertexCount) const {
        return count == 0 || (positions.size() == count * vertexCount && normals.size() == count * vertexCount &&
                              reach.size() == count && (names.empty() || names.size() == count));
    }
};
// The most targets one mesh may carry, and the most a draw blends at once (the largest |weight| each frame).
inline constexpr std::uint32_t kMaxMorphTargets = 256;
inline constexpr std::uint32_t kMaxActiveMorphTargets = 8;

// One target a draw blends, and how much.
struct ActiveMorph {
    std::uint32_t target = 0;
    float weight = 0.0f;
};
// The targets a draw blends from `weights` (one per target): at most kMaxActiveMorphTargets, the largest |weight| first,
// ties to the lower target; a zero weight is never active. Returns how many were written. The GPU blends exactly
// these, so anything on the CPU that must agree with a drawn frame (the path tracer, the bounds) asks the same question.
std::uint32_t activeMorphTargets(std::span<const float> weights, std::span<ActiveMorph> out);

// The vertex `index` of `mesh` morphed by `active` targets. The CPU twin of `morphVertex` in pbr_skinned.wgsl.
struct MeshData;
void morphVertex(const MeshData& mesh, std::span<const ActiveMorph> active, std::size_t index, glm::vec3& position,
                 glm::vec3& normal);

struct MeshData {
    std::string name;
    std::vector<Vertex> vertices;
    std::vector<std::uint32_t> indices;
    // Empty for a static mesh; otherwise exactly as long as `vertices`.
    std::vector<SkinInfluence> skin;
    MorphTargets morph; // empty for a mesh with no blend shapes
    [[nodiscard]] bool morphed() const { return !morph.empty(); }
    [[nodiscard]] bool valid() const;
    [[nodiscard]] bool skinned() const { return !skin.empty() && skin.size() == vertices.size(); }
    [[nodiscard]] std::pair<glm::vec3, glm::vec3> bounds() const; // min, max (zeros when empty)
    void computeNormals(); // smooth normals from triangle geometry (used when a file has none)
};

using MeshId = std::uint32_t;
constexpr MeshId kInvalidMesh = 0xFFFFFFFFu;

// ---- runtime LOD for an imported mesh (ADR-351) ------------------------------------------------
//
// A mesh's coarser rungs, held beside the scene's meshes rather than inside MeshData, and built by
// `assets::buildLodChain`. Three decisions are worth naming, because each closes off a shape the
// engine would otherwise have grown into.
//
// **LOD0 is the source mesh and is not stored here.** `scene.meshes[base]` is the authored geometry
// exactly, untouched, and `levels` holds only what is below it. So the offline renderer, the
// path tracer, the bounds, the mesh metrics and anything else that reads `scene.meshes` keep
// reading the asset and cannot accidentally be handed a rung -- which is §1 of the asset-LOD brief
// and is a property of the data layout rather than a rule somebody has to remember.
//
// **The chain is per mesh, not per entity.** Several entities share a MeshId -- a glTF part
// instanced twice is two entities and one mesh -- and a chain on the entity would build the same
// levels twice and let the two disagree.
//
// **The rungs are not entries in `scene.meshes`.** Appending them there would have been less
// renderer code and would have silently inflated every count that walks the mesh list: the world's
// triangle total, the mesh-bounds cache, the memory report, the offline renderer's idea of what the
// scene contains. A LOD that changes what the scene *is* is not a LOD.
struct MeshLodLevel {
    MeshData mesh;
    float targetRatio = 1.0f;   // what the chain builder was asked for
    float achievedRatio = 1.0f; // what it produced, against the source's triangles
    // Deviation from the source in the mesh's own units, as `assets::LodLevel::error` defines it:
    // an upper bound that never understates. This is what a selector thresholds on.
    float error = 0.0f;
    // Measured from the level's own geometry, so the importance evaluator can cost this rung
    // without the renderer keeping a second metrics table. Surface area is in the mesh's own units;
    // the instance's scale is applied where it is used.
    float surfaceArea = 0.0f;
    std::uint32_t triangles = 0;
    // How this level was produced, for the diagnostic that has to explain a frame. See
    // `assets::LodLevel`.
    bool sloppy = false;
    bool thinned = false;
};

struct MeshLodChain {
    MeshId base = kInvalidMesh;       // LOD0: scene.meshes[base], and never anything else
    std::vector<MeshLodLevel> levels; // LOD1..N, coarsening; empty is a legal chain that does nothing
    float sourceSurfaceArea = 0.0f;
    std::uint32_t sourceTriangles = 0;
    std::uint32_t sourceShells = 0;   // 0 when nobody counted; see assets::LodChain
    // The dead zone the selector should use around its thresholds for drawables on this mesh, as a
    // fraction of them. Carried here rather than in a renderer setting because it is authored per
    // node and the renderer sees entities: this is the only place the two meet. 0 -- frame
    // independence -- everywhere until a scene file says otherwise.
    float hysteresis = 0.0f;
    // The quality floor in pixels (rendering/representation.hpp), or negative for the calibrated
    // default. Carried here for the reason `hysteresis` is.
    float maxScreenError = -1.0f;
};

// A skinned rig in the scene (ADR-086; scene/animation.hpp holds the type). Lives here because
// Entity names one and Entity is defined in this header.
using RigId = std::uint32_t;
constexpr RigId kInvalidRig = 0xFFFFFFFFu;

// How an entity is drawn. `Water` (ADR-099) is a surface the scene pass draws through its own
// pipeline: it needs the scene's depth to know how thick it is, the environment to reflect, and a
// normal it computes itself, none of which the shared metallic-roughness path can give it. It is a
// style rather than a material flag because it decides which pipeline draws the entity, which is
// exactly what the other two values of this enum decide.
enum class MeshStyle : std::uint8_t { Lit, Grid, Water };


struct Entity {
    std::string name;
    Transform transform; // world space (hierarchies are flattened on import in 0.2)
    MeshId mesh = kInvalidMesh;
    // The rig that poses this entity's mesh (ADR-086), or kInvalidRig for a static one. When set,
    // `transform` places the character in the world and the joint matrices do the rest: a skinned
    // glTF node's own transform is ignored on import, as the specification requires.
    RigId rig = kInvalidRig;
    // The first of this entity's morph weights in its rig's pose (`Pose::weights`), or kNoMorph. Set by the importer
    // for a mesh with morph targets; the mesh's target count says how many follow.
    static constexpr std::uint32_t kNoMorph = 0xFFFFFFFFu;
    std::uint32_t morphFirst = kNoMorph;
    Material material;
    // The name the source asset gave this entity's material, when it gave one. Carried on the
    // entity rather than on the Material because Material is compared by value to decide what can
    // share a draw, and a name is a label rather than a property of the surface: two materials
    // that shade identically must keep merging into one part however they were named. What the
    // name buys is *addressing* -- it is how a scene file can say "parts/Blue/emissiveGain"
    // instead of an index nobody can predict.
    std::string materialName;
    MeshStyle style = MeshStyle::Lit;
    bool visible = true;
    // Whether the shadow passes draw this entity. Separate from `visible` because the camera's
    // visibility is the wrong question for a shadow map: a chunk of ground half a kilometre away is
    // on screen and casts nothing anyone can see, and one behind the camera is off screen and may
    // cast across the whole frame. Terrain sets this per chunk from its own shadow distance.
    bool castsShadow = true;
    // ADR-1873: whether the scene's corruption displaces this entity, and which echo copy it is (0 = the surface).
    // Set by the Composition when it flattens; never serialised.
    bool corruptTarget = false;
    std::uint8_t corruptEcho = 0;
    // ADR-3345: the shader layer (stage "surface") that draws this entity's surface; 0 = its own material. Set each frame by
    // the engine from the project's layers; never serialised.
    std::uint32_t surfaceShader = 0;
    // ADR-1097: copied from the node at flatten (heroes inferred). Read only by the live scalability levers.
    Importance importance = Importance::Normal;
    // ADR-1934: the node's slot in the gated slit's table (0 = ungated). Set at flatten; never serialised.
    std::uint8_t temporalSlot = 0;
    // Set per frame by whatever culls against the *camera* frustum (terrain does, per chunk).
    // "Off screen" and "not in the scene" are different claims, and only the second is a reason to
    // stop casting: a hill behind the camera throws its shadow across the whole frame. An entity
    // that is `visible` and `cameraCulled` is skipped by the camera passes and still offered to the
    // shadow passes, which test it against each cascade's own frustum. Runtime only: never
    // serialised, and cleared every frame by whatever set it.
    bool cameraCulled = false;
    // ADR-360: which wind body this mesh belongs to, if any. `strength` 0 -- the default, and the
    // state of every entity in every scene that does not ask otherwise -- means the vertex stage
    // returns before it evaluates anything, so this changes no existing picture.
    //
    // `origin`, `height` and `radius` describe the BODY, not this mesh, and every mesh of one body
    // must be given identical values. That is not a convenience: the deformation is a continuous
    // function of world position, and two meshes that touch stay joined only because a point in
    // space maps to one displacement. Derive them once from the group's combined bounds.
    struct WindBody {
        glm::vec3 origin{0.0f}; // the body's root in world space
        float height = 1.0f;    // metres, root to crown
        float radius = 1.0f;    // metres, axis to the widest part of the crown
        float strength = 0.0f;  // overall amplitude; 0 is off and is the default
        float trunk = 0.25f;    // how much the low, near-axis part moves
        float branch = 1.0f;    // how much the mid, mid-radius part moves
        float foliage = 1.0f;   // how much the high, far-out part moves
        float flutter = 1.0f;   // the fast rattle at the tips
        float lag = 0.25f;      // seconds the body's whole-mass lean trails the field
        [[nodiscard]] bool active() const { return strength > 0.0f; }
    };
    WindBody wind;
    // A model swaying as one tree (CompositionNode::motion): the species controls, and the frame they bend about --
    // the same root and height on every mesh of the model, measured from its combined bounds, so they stay joined.
    // `random` decorrelates one tree from the next (amplitude and flutter phase); the field does the rest.
    struct Sway {
        bool active = false;
        glm::vec3 root{0.0f};
        float height = 1.0f;
        glm::vec4 random{0.5f};
        wind::VegetationMotion motion;
    };
    Sway sway;
    // ADR-3235: a plant that leans when something passes (scene::Scene::presses). Set where contacts are set up, never
    // saved. `rootAbove` and `height` are the whole plant's, the same on every mesh of it, so it bends as one.
    struct Press {
        float give = 0.0f;      // 0 does not lean; 1 leans as far as a plant of its height does
        float rootAbove = 0.0f; // metres from the entity's origin up to the root, in the world
        float height = 1.0f;    // metres
        glm::vec2 rootAside{0.0f}; // metres from the entity's origin to the root, x and z
        float halfWidth = 0.0f; // metres: a narrow plant leans as one (contact::plantParts)
        [[nodiscard]] bool operator==(const Press&) const = default;
    };
    Press press;
    // ADR-3247: contacts leave no marks on it: a character, a plant or a thing that moves. Set where `press` is.
    bool unmarked = false;
    // ADR-376: what the tree does when it is not moving. Shares `wind`'s origin/height/radius --
    // one body, one frame, so the two cannot disagree about where the tree is. Both intensities
    // default to 0, which is the state of every entity in every scene that has not asked.
    struct TreeEnergy {
        float intensity = 0.0f;       // the conducted pulse; 0 is off
        float pulseSpeed = 0.18f;     // Hz of the slow breathing over the whole conduction
        float pulseWidth = 0.28f;     // fraction of the cycle that is lit
        float propagation = 0.16f;    // body heights per second the band climbs
        float root = 1.0f, trunk = 1.0f, branch = 0.85f, canopy = 0.6f;
        float noiseAmount = 0.35f, noiseScale = 0.08f, noiseSpeed = 2.0f;
        float bloom = 1.0f;           // how much of it reaches the emission target
        float shimmer = 0.0f;         // the canopy's travelling wave; 0 is off
        float shimmerSpeed = 0.05f, shimmerScale = 0.035f, shimmerVariation = 0.5f;
        glm::vec3 colorNear{0.20f, 0.85f, 0.55f};
        glm::vec3 colorFar{0.35f, 0.75f, 1.00f};
        [[nodiscard]] bool active() const { return intensity > 0.0f || shimmer > 0.0f; }
    };
    TreeEnergy energy;
    // ADR-903: the entity's emission gain, applied by the lit shader AFTER the material program (and
    // after every FXL lane) to everything the surface emits -- its own emission, its emissive
    // texture, its rim and its tree energy. The owning node's `emissiveBoost` writes it every frame;
    // 1, the default, is the surface exactly as its material and program make it. A multiplier on
    // `Material::emissiveIntensity` cannot do this job: a program that asserts emission discards
    // that lane (ADR-179). Runtime only: never authored, never serialised.
    float emissionGain = 1.0f;
};

// ---- lights ---------------------------------------------------------------------------------

// A light (ADR-033). Punctual kinds keep their original meaning; the area kinds add a size that
// softens both the diffuse falloff and the specular highlight (linearly transformed cones for
// Rect and Disk, representative point for Tube and Sphere). `temperature` and `tint` multiply
// `color` when the light is packed, so an artist works in Kelvin and the shader stays unchanged.
struct PunctualLight {
    enum class Type : std::uint8_t { Directional, Point, Spot, Rect, Disk, Tube, Sphere };
    // The part a light plays in a rig; used by rigs, presets and the inspector, never by shading.
    enum class Role : std::uint8_t { Key, Fill, Rim, Back, Ambient, Practical };
    std::string name;
    Type type = Type::Directional;
    Role role = Role::Key;
    glm::vec3 position{0.0f};
    glm::vec3 direction{-0.4f, -1.0f, -0.35f}; // direction the light travels (normalised by users)
    glm::vec3 up{0.0f, 1.0f, 0.0f};            // orientation of Rect/Disk/Tube emitters
    glm::vec3 color{1.0f};
    float intensity = 1.0f;       // directional: lux; point/spot: candela; area: nits over the emitter
    float temperature = 6500.0f;  // Kelvin; 6500 is neutral and leaves `color` unchanged
    float tint = 0.0f;            // -1 green .. +1 magenta, perpendicular to the Planckian locus
    float range = 0.0f;           // 0 = infinite
    float innerConeAngle = 0.0f;  // spot, radians
    float outerConeAngle = 0.7854f;
    // Area emitters: Rect uses width and height, Disk and Sphere use radius, Tube uses both.
    float width = 1.0f;
    float height = 1.0f;
    float radius = 0.25f;
    // What this light participates in beyond direct shading.
    bool castsShadow = false;      // a shadow map is allocated for it (ADR-034)
    bool contactShadow = true;     // screen-space contact march when it casts
    float shadowStrength = 1.0f;   // 0 = no shadowing, 1 = full
    // Art Pass 2 (ADR-1888): a fire's flicker -- the intensity times 1 + flicker x noise(t x flickerRate), noise in
    // -1..1 from two incommensurate frequencies, a pure function of the clock (seek-safe). 0 = steady.
    float flicker = 0.0f;
    float flickerRate = 6.0f;
    float shadowBias = 0.0015f;    // normal-offset scale in world units
    float softness = 1.0f;         // multiplies the penumbra width of a soft-shadowed light
    // ADR-2491: a directional light's angular radius, radians (the file says degrees): the size of the sun or moon as
    // the path tracer sees it, so its shadows soften with the blocker's distance as a real disc's do. 0 is a perfect
    // direction (hard shadows), the default, which leaves every traced pixel as it was. The raster ignores it (its
    // penumbra is `softness`'s).
    float angularRadius = 0.0f;
    // In-scattering into the volumetric atmosphere (ADR-032 volume pass), read by the march
    // through GpuLight/LightUniform. 1 = this light lights the air as much as it lights
    // surfaces, 0 = it does not touch the fog. The default is 1 so a hand-authored light
    // behaves the obvious way; light rigs set it per light and default their own to 0, so a rig
    // opts each source into the haze deliberately.
    float volumetricStrength = 1.0f;
    // ADR-2214: whether this light's shadow views also shadow the air it lights (volumetric lighting). It
    // shares the surface's views -- there are no volumetric-only shadow maps -- so it means something only
    // with `castsShadow`.
    bool volumetricShadow = true;
    bool diffuseOnly = false;
    bool specularOnly = false;
    bool enabled = true;
};
[[nodiscard]] const char* lightTypeName(PunctualLight::Type type);
[[nodiscard]] std::optional<PunctualLight::Type> lightTypeFromName(std::string_view name);
[[nodiscard]] const char* lightRoleName(PunctualLight::Role role);
[[nodiscard]] std::optional<PunctualLight::Role> lightRoleFromName(std::string_view name);
// Every light type and role, in enumerator order: what the two `FromName`s accept (ADR-2152's schemas read these).
[[nodiscard]] std::span<const PunctualLight::Type> allLightTypes();
[[nodiscard]] std::span<const PunctualLight::Role> allLightRoles();
// Linear sRGB of a black body at `kelvin` (1500..12000), normalised to luminance 1, with `tint`
// applied perpendicular to the locus. 6500 K with tint 0 returns white.
[[nodiscard]] glm::vec3 colorTemperatureToRgb(float kelvin, float tint = 0.0f);

// The emitting area of a light, in square metres: Rect is width x height, Disk and Sphere are
// pi r^2, Tube is 2 r x its length (`width`), and a Directional, Point or Spot light has no
// extent and returns 1.
//
// This is not a convenience. `intensity` means candela on a punctual light and **nits over the
// emitter** on an area one, and the number that converts between them is this area -- so
// `LightRig::expand` divides by it to turn an illuminance at the subject into a radiance, and
// `rendering::lightInfluenceRadius` multiplies by it to find how far the emitter throws. Those two
// have to be the same area or a rig's light is packed with a reach computed for a different light,
// which is why it is here rather than private to either of them.
[[nodiscard]] float emitterArea(PunctualLight::Type type, float width, float height, float radius);
[[nodiscard]] float emitterArea(const PunctualLight& light);

// ---- environment ------------------------------------------------------------------------------

// ADR-1864: a thin streak cloud layer painted into the analytic sky -- cirrus, as the canyon's dusk has it. Analytic: each
// direction is projected onto a plane `altitude` metres up and a stretched fbm decides the cover there; no volume march.
// It is part of the one sky (the cube, the background, the CPU twin), so reflections and the lighting see it too.
// `amount` 0 (the default) is no layer, and the sky is bit-identical to one without it.
struct SkyCirrus {
    float amount = 0.0f;       // 0 off .. 1 the streaks at full opacity
    float coverage = 0.55f;    // the fbm level above which there is cloud (higher = fewer, thinner streaks)
    float softness = 0.25f;    // how far above `coverage` the cloud is full
    float altitude = 3500.0f;  // metres: the layer's height (sets how fast streaks crowd toward the horizon)
    float length = 6000.0f;    // metres: the noise scale along the streaks
    float width = 300.0f;      // metres: ... and across them
    float direction = 0.0f;    // degrees: the streaks' axis, from +X toward +Z
    glm::vec3 litColor{1.0f, 0.78f, 0.62f};   // radiance of a streak's sunward side (before the sky's intensity)
    glm::vec3 shadeColor{0.32f, 0.30f, 0.52f}; // ... and of its far side
    float sunScatter = 1.0f;   // forward scattering: streaks brighten toward the sun
    float seed = 0.0f;         // offsets the pattern
    // ADR-1865: a large-scale modulation that gathers the streaks into a few broad bands with clear sky between them,
    // varied in length, spacing and brightness. 0 is the even layer of ADR-1864; 1 is fully banded.
    float bands = 0.0f;
    float bandWidth = 6000.0f; // metres: the bands' scale across the streaks (along them it is 3x `length`)
    // The share of the layer the sky CUBE carries -- the lighting and every reflection of the sky. A cube face is
    // too coarse for a streak: at 1 a mirror-still river shows the layer as soft blotches; the visible sky is
    // always the full, sharp layer.
    float reflection = 1.0f;
};

// The sky's authored parameters. `enabled` defaults on; the renderer only reaches for the sky when
// the scene has no environment map, so an existing scene gains reflections and keeps its look.
struct SkySettings {
    bool enabled = true;
    glm::vec3 zenithColor{0.055f, 0.105f, 0.235f};
    glm::vec3 horizonColor{0.300f, 0.340f, 0.420f};
    glm::vec3 groundColor{0.045f, 0.042f, 0.038f};
    float hazeWidth = 0.25f;         // turbidity-like: how far up the horizon colour reaches (0..1)
    glm::vec3 sunColor{1.0f, 0.93f, 0.82f};
    float sunIntensity = 8.0f;       // radiance of the disc, relative to the sky gradient
    float sunAngularRadius = 0.045f; // radians (~2.6 degrees; wider than the real sun so a 128 px
                                     // prefiltered cube resolves it)
    float sunGlowWidth = 0.18f;      // radians; the exponential halo around the disc
    float intensity = 1.0f;          // multiplies the whole sky, and is the IBL intensity in shading
    bool showBackground = false;     // draw the sky behind the scene instead of the background colour
    bool useKeyLight = true;         // take the sun direction from the scene's key light
    glm::vec3 sunDirection{0.35f, 0.75f, 0.55f}; // fallback direction *towards* the sun
    SkyCirrus cirrus;                // ADR-1864
};

// ADR-345. Which background the scene pass should draw, as a function of the environment alone.
//
// Extracted from `SceneRenderer::render` so it can be tested: it used to be one expression inline
// in the middle of a render pass, and the only way to find out what it did was to render. The
// three answers are exclusive and the order matters.
enum class SkyBackground : std::uint8_t {
    FlatColour,   // no IBL, or an IBL the scene did not ask to stand behind the world
    Analytic,     // evaluate the procedural sky directly (ADR-345)
    IblCube,      // sample whatever the IBL was built from -- a map's equirect or the sky's cube
};

// ADR-705: Horizon Density's hard range. 8 makes the air nine times as dense a kilometre out, well
// past anything that still reads as distance rather than as a wall.
inline constexpr float kHorizonDensityMax = 8.0f;

// ADR-1151: reflection-only light bands (scene/reflection_bands.hpp has the file block and the shading twin).
inline constexpr int kMaxReflectionBands = 4;

struct ReflectionBand {
    glm::vec3 axis{0.0f, 1.0f, 0.0f}; // the ring's axis (normalised when packed)
    float offset = 0.0f;              // dot(dir, axis) at the band's centre line (-1..1); 0 = a great circle
    float width = 0.04f;              // angular half-width, as a Gaussian sigma in direction-cosine units
    float intensity = 1.0f;           // radiance at the centre line (0 = off)
    int segments = 0;                 // 0 = a continuous ring; n = n dashes turning with `phase`
    float warmth = 0.5f;              // 0 cool .. 1 warm
    float rate = 0.07f;               // dash turns per unit of phase
};

struct ReflectionSoftbox {
    float intensity = 0.0f;  // the broad lobe's peak (0 = no soft box)
    float azimuth = 0.8f;    // radians about +Y (0 = toward +X)
    float elevation = 0.5f;  // radians above the horizon
    float falloff = 2.6f;    // the lobe's sharpness: exp((dot(dir, key) - 1) * falloff)
    float skyFill = 0.0f;    // a faint fill that rises toward +Y
};

struct ReflectionBands {
    bool enabled = false;    // the block was authored
    float phase = 0.0f;      // advances the dashes (a route or the timeline drives it)
    float rotation = 0.0f;   // radians: the whole rig about world +Y
    float gain = 1.0f;       // multiplies every band and the soft box
    ReflectionSoftbox softbox;
    std::vector<ReflectionBand> strips; // at most kMaxReflectionBands
};

struct Environment;
[[nodiscard]] SkyBackground skyBackgroundFor(const Environment& env, bool haveIbl, bool iblFromSky);

struct Environment {
    bool stylized = false;
    glm::vec3 backgroundColor{0.012f, 0.012f, 0.02f};
    float brightness = 1.0f;     // global exposure multiplier applied in tone mapping
    float gridIntensity = 0.6f;
    TextureId environmentMap = kInvalidTexture; // equirectangular Rgba32Float, 2:1
    float environmentIntensity = 1.0f; // multiplies the IBL that lights surfaces
    float environmentRotation = 0.0f;  // radians about +Y; rotates the visible sky and its lighting
                                       // together, so the moon and the moonlight cannot separate
    bool showSkybox = true;
    // ADR-345. Draw the *analytic* sky as the background even when `environmentMap` is bound, so a
    // scene can be lit by an HDRI and still stand under a procedural sky whose colours move.
    // Before this the two were one choice -- the skybox was always whatever the IBL was built
    // from -- and a day/night cycle's zenith/horizon/ground curves were simply inert in any scene
    // that used an HDRI. Default false: no existing world changes.
    bool proceduralSkyBackground = false;
    float skyboxBlur = 0.0f; // 0 = sharp, 1 = fully prefiltered
    // ADR-049. What the sky looks like and how much light it casts are two looks, not one: a night
    // valley wants a sky dark enough to read as night and an IBL bright enough to keep shadowed
    // rock off black. `skyIntensity` scales only the background pass; `environmentIntensity` only
    // the shading. One number cannot be both, and before this it was one number.
    float skyIntensity = 1.0f;
    // ADR-2103: a per-channel multiplier on the visible sky (the background pass and the fog's view of the sky), after
    // `skyIntensity`. White is the sky as authored. Lets a palette arc move an equirect nebula's hue slowly.
    glm::vec3 skyTint{1.0f};
    // How much of the sky reaches the selective-bloom mask (ADR-039's emission target). 0 is the
    // pre-ADR-049 behaviour -- a bright environment never glows -- and is still the default,
    // because on a sky with a real sun in it anything else blows out the frame. A moon wants
    // about 0.3.
    float skyBloom = 0.0f;
    // ADR-049: aim the key light away from the environment map's brightest direction. The moon you
    // can see and the moonlight falling on the terrain then come from the same pixel by
    // construction, instead of by an author keeping two numbers in step by hand.
    bool lightFromEnvironment = false;
    // ADR-1882: false drops the constant blue hemisphere a surface gets when there is no environment map and no sky
    // (a black sky lights nothing; the Moon's shadows took its cast). True, the default, is every scene before it.
    bool fallbackAmbient = true;
    // Shadow cascades, overriding the quality tier when non-zero. It belongs to the scene because
    // it is a property of the world's scale rather than of the machine: on a 640 m landscape lit by
    // a low moon, dropping the third cascade cost 0.67% of pixels a difference of more than 6/255
    // and saved about 11 ms of an 85 ms frame at 2880x1800 -- by a distance the largest single
    // saving found in this renderer. On an object-scale scene the third cascade earns more.
    std::uint32_t shadowCascades = 0; // 0 = whatever the tier says
    // ADR-1867: the cascade shadow map's resolution (square, per cascade), when the scene needs more than its tier gives
    // -- a low sun stretches a texel along every receiver it grazes. 0 = whatever the tier says; otherwise 256..8192,
    // and it never lowers a tier's resolution.
    std::uint32_t shadowResolution = 0;
    // How far the directional cascades reach, in view depth (metres), overriding ADR-112's
    // automatic rule when positive. 0 = automatic, which is what every scene that does not set it
    // gets, so this changes no picture but the one that asks for it.
    //
    // It belongs to the scene for the reason `shadowCascades` does, and ADR-112 says so itself:
    // "where the shadows stop is composition". The automatic rule chooses the range that keeps the
    // coarsest cascade texel under `shadowTexelTarget` -- 8 cm, which works out at about 77 m
    // whatever the world is, because the target and the reference resolution are both fixed. That
    // is the right answer for a scene shot from inside itself and the wrong one for a monument
    // photographed from two hundred metres away: the whole subject then sits past the last
    // cascade, every fragment reads as unshadowed, and a shadow-casting key light casts nothing.
    // Measured on examples/treeisland: the range was 77 m and the nearest geometry was at 110.
    //
    // Lengthening the range coarsens the far texel in proportion -- 2 * k * range / resolution,
    // k about 1.06 at 16:9 -- so a scene that sets this is trading small-detail shadows for having
    // any shadows at all, and should set it to about the depth its subject actually spans.
    // Clamped to the camera's own planes where it is read.
    float shadowRange = 0.0f; // 0 = ADR-112's automatic range
    // ADR-1858: the least distance (metres) every directional cascade's light-space volume reaches back toward the sun.
    // A cascade pulls back at most 3x its own radius, so under a low sun a near cascade drops occluders the far cascades
    // keep, and a surface crossing between them pops in and out of shadow. A scene of tall relief under a low sun sets
    // this to about relief height / tan(sun elevation). 0 (the default) changes nothing.
    float shadowCasterReach = 0.0f;
    // Musical Geography, CP-A r3: screen-space AO faded out with view depth (metres). GTAO rebuilds its normals from
    // depth, so a field of small steps (a stepped tile landscape) reads as creases everywhere it is far enough that each
    // step is a few pixels: speckle and dashes. Between `aoFadeStart` and `aoFadeEnd` the occlusion eases to none, so
    // near creases keep their AO and far ones stop speckling. Both 0 (the default) = no fade, byte-identical.
    float aoFadeStart = 0.0f;
    float aoFadeEnd = 0.0f;
    // Musical Geography, Phase 5: the AO's world radius in metres. 0 (the default) keeps the automatic radius -- 5% of
    // the distance to the camera's target, 0.15..4 m -- which a flight (whose target is a look-ahead point far out)
    // drives to 4 m, so every 8 cm tile gap becomes a well and reads as a black line from a low camera.
    float aoRadius = 0.0f;
    // Musical Geography, Phase 5: the horizon fill, 0..1. A world of finite extent ends some way below the horizon,
    // and between its edge and the horizon the sky's flat ground colour shows: a band. A ground that went on would be
    // pure fog out there, so below the horizon the visible sky eases to exactly what the surface fog fades a distant
    // surface toward (its colour, or the sky's radiance where the fog takes the sky's colour). 0 (the default) = off.
    float horizonFill = 0.0f;
    // ADR-1953: Musical Geography's moving ground -- waves, breathing, rolling and rings, one block every "tiles"
    // generator in the scene follows (scene/tile_terrain.hpp). Inactive (the default) = the static ground, unchanged.
    TileDynamics tileDynamics;
    // ADR-1867: the cascades' split scheme -- 0 uniform .. 1 logarithmic (Zhang's practical split). A negative value (the
    // default) keeps the engine's 0.85. A scene whose shadowed walls sit mid to far lowers it, moving texels out of
    // the first metres and into the walls.
    float shadowSplitLambda = -1.0f;
    // ADR-1406: a scene may say it has no use for screen-space ambient occlusion or contact shadows (an unlit, painted
    // world). Either costs the depth prepass -- the whole opaque geometry drawn twice -- which for a deformed procedural
    // ground re-runs every deformer per vertex. Both default on; the quality tier still decides when they are on.
    bool ambientOcclusion = true;
    bool contactShadows = true;
    // ADR-1406: ask for the depth prepass whatever else wants it -- a deep, self-occluding surface with a costly material
    // gains more from early depth rejection (hidden fragments never shaded) than the extra geometry pass costs
    bool depthPrepass = false;
    // ADR-1820: screen-space reflections on glossy opaque entities (a Hi-Z march of this frame's depth, read from the
    // refraction copy, falling back to the environment). Off by default: a scene opts in, and the quality ladder
    // (QualitySettings::glossySsr) still decides whether it runs.
    bool glossyReflections = false;
    // Procedural sky (ADR-036): used as the image-based lighting source whenever `environmentMap`
    // is unset, so metals and rough surfaces always have something to reflect. See scene/sky.hpp.
    SkySettings sky;
    // The colour the air fades a surface towards, where the surface pass carries the air (ADR-705,
    // below). The skybox is untouched. Default colour = the default background colour.
    //
    // ADR-705 (resolving ADR-569): there is no separate surface-fog density any more. The surfaces
    // are fogged by THE SAME air the volumetric march integrates -- extinction `volumeDensity *
    // volumeAbsorption`, the same height layer, the same Beer--Lambert law -- and the only split is
    // WHERE each pass carries it: the march out to `volumeMaxDistance`, the surface pass in closed
    // form beyond. `fogDensity`, the exp-squared density that used to sit here, is removed rather
    // than aliased (ADR-441); ADR-705 lists what every scene that set it was re-tuned to.
    glm::vec3 fogColor{0.012f, 0.012f, 0.02f};
    // ADR-918: how much of the colour the surface fog fades towards is the SKY'S OWN RADIANCE in the
    // direction of the ray, rather than `fogColor`. 0 (the default) is the constant colour, the fog
    // every scene had before, to the bit. 1 is aerial perspective: a distant ridge fades into the
    // sky behind it -- the analytic sky or the environment map, and the aurora and comets drawn over
    // it -- so a rim seen against a bright horizon reads as air instead of as a dark cut-out. The
    // sky is read low-passed, through a small map rebuilt every frame, so the fog carries the sky's
    // colour and brightness by direction and none of its fine structure. Below the horizon the map
    // holds the horizon's own radiance: looking down into a valley, the air between is lit by the
    // sky, not by the ground colour the sky draws beneath its horizon.
    float fogSky = 0.0f;
    // ...and HOW FAR AWAY the fog is fully the sky's colour, in metres. Nearer air keeps `fogColor`,
    // blending smoothly towards the sky's radiance with distance (`smoothstep(0, distance, d)`), the
    // shape production engines use for directional in-scattering: the far rim matches the sky
    // behind it, while ground mist in front of the camera stays the colour it was tuned as instead of
    // glowing with the horizon's brightness. 0 (the default) is automatic: three of the fog's own
    // extinction lengths, where a level ray through the base density is 95% fog -- which is where a
    // far ridge would otherwise have been a cut-out.
    float fogSkyDistance = 0.0f;
    // ADR-2108: surfaces farther than this many metres are part of the sky (a moon or a planet drawn as a mesh tens of
    // kilometres out) and take no surface fog; the sky itself is never fogged either. 0 (the default) = off: every
    // surface is fogged by its distance, as before.
    float fogSkyBeyond = 0.0f;
    // ADR-058: how much of the volumetric's mist layer the *surface* fog sees. At 0 the distance
    // above is uniform, which is what it has always been; at 1 the view ray is integrated through
    // the same flat-topped layer the volumetric marches (uniform up to `fogHeight`, thinning by
    // `fogHeightFalloff` per metre above it), so a ridge or a canopy crown standing clear of the
    // mist is seen through less of it than the valley floor behind it. The two describe the same
    // air and share its geometry deliberately: a scene whose fog bank has one height in the march
    // and another on the surfaces inside it does not read as one atmosphere.
    float fogHeightAmount = 0.0f; // 0 = uniform distance fog (the default, bit-identical)
    // ADR-058: the styled path's hemisphere ambient, and the least of it a fully occluded surface
    // keeps. These were shader constants until a measured need moved them: across the whole of
    // Glowmere Valley the ambient was the brightest term in the image, no pixel in any frame fell
    // into the shadow band, and 98% of every frame sat in the midtones -- so the scene's own
    // glowing flora had nothing darker to glow against, and distance fog lighter than the ground
    // could not separate a far ridge from a near one. The defaults below are exactly the constants
    // the shader used to carry, so a styled scene that names none of them renders as it did.
    // ADR-574, recorded HERE rather than only in a fog ADR because these three are lighting and
    // their owner will read this struct before they read anything about fog. **None of ADR-058's
    // four controls is drawn on any panel.** `fogHeightAmount` above now has a parameter and a
    // row; these three do not have a row, and two of them do have parameters:
    //
    //   styledSkyAmbient      registered parameter, NO panel row
    //   styledGroundAmbient   registered parameter, NO panel row
    //   styledAmbientFloor    no parameter at all, NO panel row
    //
    // The middle state is the strange one and is worth naming: **a quantity a machine can drive
    // and a person cannot find.** A modulation route or an automation curve can move the styled
    // ambient; an artist looking for it in the Environment panel will conclude the engine does not
    // have the control. ADR-574's rule: a capability with no control teaches an artist that the
    // system cannot do it, and nobody files a bug about a feature they do not know exists.
    //
    // The comment that used to justify all four -- "nothing about them is animated, so they are
    // copied, not picked" -- was false about two of them and circular about the rest; see
    // ADR-574. This is a measurement, not a request: whoever owns the styled hemisphere decides
    // whether it wants rows.
    glm::vec3 styledSkyAmbient{0.38f, 0.56f, 0.65f};   // reaches an up-facing normal
    glm::vec3 styledGroundAmbient{0.12f, 0.10f, 0.22f}; // reaches a down-facing one (bounce)
    float styledAmbientFloor = 0.68f;                   // ambient left where occlusion is total
    // Volumetric atmosphere (ADR-032): raymarched after the lit pass (rendering::VolumeRenderer).
    // Density = volumeDensity * heightFalloff(y) * (1 + noise) * densityField(p) where the height
    // term is exp(-max(0, y - fogHeight) * fogHeightFalloff), the noise term is
    // volumeNoiseAmount * (fbm3(p * volumeNoiseScale + t * volumeNoiseSpeed) * 2 - 1) and the
    // field term is the named scalar field's sample (1 when unset). Lit by the key light with a
    // Henyey–Greenstein phase (volumeAnisotropy) and self-emitting with volumeEmission × the
    // named colour field (or fogColor).
    float volumeDensity = 0.0f;            // 0 = off; also §7's "ground density" -- the layer's full value
    float fogHeight = 0.0f;                // height above which density falls off
    float fogHeightFalloff = 0.0f;         // 0 = uniform
    // ADR-568 (the fog brief's §7). Both default to the model this had before, exactly: at
    // `fogUpperDensity` 0 and `fogHeightCurve` 0 the profile is `exp(-falloff * max(0, y - height))`
    // to the last bit, which `test_height_fog_gpu.cpp` asserts rather than assumes.
    //
    // They live here rather than on the fog-bank effect because they describe the WHOLE
    // atmosphere: the volumetric march, the surface distance fog and the particle transmittance
    // estimate all read the same layer (ADR-567), and a scene whose passes disagree about where
    // the air is does not read as one place.
    float fogUpperDensity = 0.0f;          // fraction of the layer's density left at any height
    float fogHeightCurve = 0.0f;           // 0 = exponential tail, 1 = a layer with a definite top
    // ADR-715 (ADR-575 §18, "fog sits in valleys"): how far the layer's reference follows the
    // terrain. The layer's top is `fogHeight + fogGroundFollow * ground(x, z)`, so 0 is the flat
    // plane this always was -- bit for bit, `test_terrain_fog_gpu.cpp` asserts it -- and 1 measures
    // `fogHeight` from the terrain surface under each sample -- a blanket of constant thickness,
    // which is LESS valley-and-ridge contrast than the flat plane, not more (ADR-715's finding).
    // Between, the layer's surface is a flattened copy of the ground. Every
    // reader of the layer applies it (the march, the surface integral, the particle estimate), and
    // a scene with no terrain is unchanged at any value.
    float fogGroundFollow = 0.0f;
    // ADR-717: the layer POOLS. Its top is measured from `mix(follow * ground, basin, fogPooling)`,
    // where `basin` is the terrain low-passed over `world::kTerrainBasinSigma` metres -- above the
    // floor in a valley, below the crest on a ridge -- so at 1 the layer's surface lies nearly flat
    // across each basin and the fog is deep in valleys and thin over ridges. 0 is ADR-715's layer
    // bit for bit; a scene with no terrain is unchanged at any value.
    float fogPooling = 0.0f;
    // ADR-1908: the surface fog's extinction by colour. 0 (the default) is the one grey extinction there always was, to
    // the bit; otherwise each channel's optical depth is scaled by its weight -- water's (3, 1, 0.7) loses red first,
    // then green, so distance tints toward blue-green (scene key `fogSpectral`, parameter `scene/fogSpectral`).
    glm::vec3 fogSpectral{0.0f};
    // ADR-1910: the water column. Light reaching a surface under water has come down from the surface (sun, sky,
    // ambient) or across from a lamp in the water, and loses each channel to absorption on the way:
    // exp(-waterDownwelling * metres of water). waterSurface is the surface's world y; all-zero downwelling is off.
    // Scene keys `waterSurface`, `waterDownwelling`; parameters `scene/waterSurface`, `scene/waterDownwelling`.
    float waterSurface = 0.0f;
    glm::vec3 waterDownwelling{0.0f};
    // ADR-705, the brief's §7 Horizon Density: extra extinction that grows with distance from the
    // eye. The air at distance s is `1 + horizonDensity * s / 1000` times as dense as at the eye,
    // so 1 doubles it a kilometre out. Applied by the march to every sample of the environment
    // layer, by the surface pass in closed form past the march's reach and by the particle
    // estimate, from this one number. 0 is off and is bit-identical to having no such control.
    float horizonDensity = 0.0f;
    // ADR-570 (the fog brief's §20 and §22): the self-shadow march. At each march sample a short
    // secondary ray goes toward each light that lights the air, through the PLACED MEDIA's own
    // density, and that light's in-scatter is attenuated by the transmittance. It is what makes a
    // bank brighter on the side facing the light than the side away from it, and it is where a
    // light shaft comes from -- the same density, not a screen-space effect (§22 asks for exactly
    // that and warns against the cheap version).
    //
    // 0 steps is OFF and is the default, because this multiplies the field evaluations per march
    // step and ADR-562 §8 measured that those are the cost of this pass. 2 is enough for a soft
    // directional darkening; 4-6 reads as a shaft. See ADR-570 for the measured numbers.
    int volumeShadowSteps = 0;             // 0 = off
    float volumeShadowStrength = 1.0f;     // 1 = physical; less lets light further in
    float volumeScattering = 1.0f;         // in-scatter strength
    float volumeAbsorption = 0.5f;         // extinction multiplier
    float volumeAnisotropy = 0.3f;         // HG g in (-1, 1)
    // ADR-053: how strongly the clustered local lights light the air. 0 skips them entirely --
    // the march is half-resolution but still steps every pixel, so sampling a froxel's lights
    // costs about as much again as the same lights cost on the surfaces they lit, and a scene
    // with thin air gets nothing for it. Scenes with real fog around glowing things turn it up.
    float volumeLocalLights = 0.0f;
    float volumeNoiseAmount = 0.0f;
    float volumeNoiseScale = 0.1f;
    float volumeNoiseSpeed = 0.1f;
    float volumeEmission = 0.0f;
    int volumeSteps = 32;                  // raymarch samples per pixel
    // ADR-461: how much of a step each pixel's march start is randomised by, 0..1. 1 is a full
    // uniform step and is what the pass has always done; 0 starts every pixel at the middle of its
    // first step.
    //
    // It belongs HERE, beside the step count and not in `QualitySettings`, and the reason is
    // ADR-035's rule: a tier may scale "sample counts, resolutions and history lengths" and this is
    // none of those. It is a property of the medium the scene authors -- specifically of how much
    // that medium varies across one step -- so the scene that chose the step count is the thing
    // that knows the answer.
    //
    // Jitter exists to turn banding into noise, and it is worth it when the medium varies LITTLE
    // over a step. The cosmic vortex is the opposite case: at 4000 m over 32 steps a step is 125
    // metres and the funnel changes completely across one, so a full-step offset between
    // neighbouring pixels is 125 metres of uncorrelated displacement and it reads as
    // salt-and-pepper. Measured on the shipped hero frame, ADR-389's grain metric: **1.457 at 1.0,
    // 1.357 at 0.5, 1.066 at 0.25, 0.436 at 0** -- monotone, and a 70% fall for nothing.
    //
    // The default stays at 1.0 so that no existing frame moves (ADR-371's lesson: do not ship a
    // change the owner can see and did not ask for). Two controls say lowering it is safe where it
    // helps: the Volumetric Lab's transmittance ladders -- flat slabs at right angles to the view,
    // which is the case banding is worst in -- pass unchanged at 0, and Glowmere Valley 2's real
    // fog at only 12 steps moves by a mean of **0.024 luminance levels** with 44 of 921600 pixels
    // past two levels and no change in its row structure.
    float volumeJitter = 1.0f;
    // ADR-705: how far the MARCH carries the air. Past it the surface pass integrates the same air
    // in closed form, so this is a cost/fidelity split rather than where the fog ends: nearer
    // than it the air is lit (in-scatter, shadows, local lights), beyond it it fades towards
    // `fogColor`. 0 means no march at all -- the whole ray is integrated analytically, which is
    // what a scene that only wants distance fog asks for, at none of the march's cost.
    float volumeMaxDistance = 200.0f;
    // ADR-2210: the froxel lighting (scene/volumetric_light.hpp). Off by default; with it on, the froxel
    // carries this environment's air out to `volumetricLight.distance` and the march keeps only the media.
    VolumetricLight volumetricLight;
    // ADR-387: the cosmic vortex used to live here, as a singleton on the environment. It is an
    // authored `world::EffectInstance` of kind `Vortex` now, for the reason the consolidation
    // spec gives: a scene's artistic phenomena are instances inside a reusable system, not fields
    // on the world. A scene file that still carries `environment.vortex` is migrated on load.
    std::string volumeDensityField;        // scalar field name ("" = none)
    std::string volumeColorField;          // colour field name ("" = fogColor)
    // ADR-055: what the air is doing over this world. It sits on the environment because it is a
    // property of the weather rather than of any one object, and because every consumer (vegetation
    // now, particles and cloth later) has to agree about it or the world stops being one place.
    wind::WindParams wind;
    // ADR-1151: reflection-only light bands (off unless `environment.bands` is authored).
    ReflectionBands bands;
};

inline SkyBackground skyBackgroundFor(const Environment& env, bool haveIbl, bool iblFromSky) {
    if (!haveIbl || !env.showSkybox) {
        return SkyBackground::FlatColour;
    }
    // The analytic sky only decouples anything when a *map* is the IBL. With the procedural sky
    // already the IBL source, its cube is what the lighting was built from and sampling it is both
    // cheaper and guaranteed to agree with the shading.
    if (env.proceduralSkyBackground && env.sky.enabled && !iblFromSky) {
        return SkyBackground::Analytic;
    }
    // ADR-036: a procedural sky lights the scene without necessarily standing behind it.
    if (iblFromSky && !env.sky.showBackground) {
        return SkyBackground::FlatColour;
    }
    return SkyBackground::IblCube;
}

} // namespace avgen::scene
