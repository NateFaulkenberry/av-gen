#pragma once

// GPU particle system description (milestone 0.5, ADR-015). The CPU only holds settings; the
// simulation lives in compute shaders (rendering/particle_renderer). Every field here is a
// modulation target through registerParticleParameters().

#include "core/error.hpp"
#include "params/parameter_set.hpp"
#include "scene/importance.hpp"

#include <glm/glm.hpp>

#include <cstdint>
#include <array>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::scene {

// ---- lifetime curves (ADR-040) ------------------------------------------------------------
// Small keyframed curves over normalised age (0 = birth, 1 = death), linearly interpolated and
// clamped outside the first and last key. A curve with fewer than two keys is *empty* and the
// linear start-to-end ramp is used instead, so every scene authored before curves existed
// renders bit-identically. At most kMaxCurveKeys keys: they are packed into the particle
// uniforms and evaluated in the vertex shader (see shaders/particles.wgsl `curveAt`).
constexpr int kMaxCurveKeys = 8;

struct CurveKey {
    float t = 0.0f;
    float value = 0.0f;
};
struct ColorKey {
    float t = 0.0f;
    glm::vec3 color{1.0f};
};

// evaluate() is the CPU reference for the shader: the same clamped piecewise-linear result.
struct ParticleCurve {
    std::vector<CurveKey> keys; // ascending t; at most kMaxCurveKeys are uploaded
    [[nodiscard]] bool active() const { return keys.size() >= 2; }
    [[nodiscard]] float evaluate(float t) const;
};
struct ParticleColorCurve {
    std::vector<ColorKey> keys;
    [[nodiscard]] bool active() const { return keys.size() >= 2; }
    [[nodiscard]] glm::vec3 evaluate(float t) const;
};

// ---- trails (ADR-040) ---------------------------------------------------------------------
// A trail keeps kMaxTrailPoints - 1 previous positions per particle in a ring that is part of
// the simulation state, so two runs of the same frame sequence produce the same ribbon.
constexpr std::uint32_t kMaxTrailPoints = 32;
// 16 bytes per history point (a vec4 in a storage array). The budget is per system and is what
// validateParticleSystem() enforces: it makes trails usable for hero emitters (32 k x 32 points
// = 16 MiB) and refuses them for million-particle systems.
constexpr std::uint64_t kTrailBytesPerPoint = 16;
constexpr std::uint64_t kMaxTrailBytes = 64ull << 20;

// Spline: emits along the scene spline named `spline` (position = S(u) + jitter within extent.x).
enum class EmitterShape : std::uint8_t { Point, Sphere, Disc, Box, Spline };
// ADR-370: the silhouette a particle draws with.
// ADR-1153: Flake, an oriented metal flake that is dark unless its normal reflects a band.
enum class ParticleShape : std::uint8_t { Round, Leaf, Flake };
enum class ParticleBlend : std::uint8_t { Additive, Alpha };

// ADR-520: what a particle does when it reaches the collision height.
//
// `None` is the default and is what every particle in the repository did before this existed:
// nothing, it falls through the ground and lives out its lifetime underneath it.
enum class CollisionResponse : std::uint8_t {
    None,   // fall through (the old behaviour)
    Kill,   // die on contact
    Bounce, // reflect, keeping `collisionRestitution` of the normal speed -- spray, hail, grit
    Splash, // a SECOND LIFE: the particle is reborn at the impact point as a ground-aligned
            // expanding ring, which is what a drop landing actually leaves behind. See the note
            // on `splashSize` for why this is one particle and not a burst of them.
};
[[nodiscard]] const char* collisionResponseName(CollisionResponse mode);
[[nodiscard]] std::optional<CollisionResponse> collisionResponseFromName(std::string_view name);

enum class FieldForceMode : std::uint8_t { Force, Velocity, Turbulence, Kill };
[[nodiscard]] const char* fieldForceModeName(FieldForceMode mode);
[[nodiscard]] std::optional<FieldForceMode> fieldForceModeFromName(std::string_view name);
struct FieldForce {
    std::string field;               // FieldSpec name in Scene::fields
    FieldForceMode mode = FieldForceMode::Force;
    bool enabled = true;
    float strength = 1.0f;
    float mix = 1.0f;                // Velocity mode blend
    glm::vec3 axis{0.0f, 1.0f, 0.0f}; // scalar-field direction
};
constexpr int kMaxFieldForces = 4;

// Cluster centres that are real scatter instances rather than `clusterRand` points.
//
// A terrain's trees are not nodes: they are scatter layers, tens of thousands of placements that
// `world::scatter` produces and the procedural objects upload as instance records. Those records
// are on the CPU as well as the GPU -- `ProceduralGeometry::instances` is exactly what is uploaded
// -- so a swarm can be centred on an actual tree without anything re-deriving where the trees are.
//
// Each frame the CPU takes every instance of the named layers that passes the gate, keeps the ones
// within `viewDistance` of the camera, nearest first, at most `clusterCount` of them, and uploads
// the centre of each one's crown (scene/scatter_anchors.hpp). The table is a pure function of the
// scene and the camera, never of frame history, so a scrub lands on the same swarms (ADR-360).
// Each particle keeps the anchor it was born at, and the system's attractor -- strength, radius
// and orbit, as authored -- pulls it round that anchor rather than round `attractorPosition`.
//
// The gate is the one a material program can read: `instanceRandom.w < randomBelow`, and with
// `litOnly` the specimen must also be one `emissiveSparsity` left lit (a non-zero
// `instanceEmissive`). A program that tests the same `instanceRandom.w` therefore lights exactly
// the trees the swarms circle, which is what lets the two read as one effect.
struct ScatterAnchor {
    std::string terrain;             // the terrain node whose scatter layers are read
    std::vector<std::string> layers; // scatter layer names on it
    float randomBelow = 1.0f;        // instanceRandom.w < this; 1 takes every instance
    bool litOnly = false;            // and only specimens with a non-zero instance emissive
    float viewDistance = 50.0f;      // metres from the camera to the crown centre
    [[nodiscard]] bool active() const { return !terrain.empty() && !layers.empty(); }
};
// The most anchors one system can use at once: the size of the table in the particle uniforms.
constexpr std::uint32_t kMaxScatterAnchors = 64;

// ---- ADR-1140: a latent SDF force ------------------------------------------------------------
// Particles are pulled onto the zero set of a named SDF object (`Scene::sdfs`, matched by its
// flattened name), each one gated by its own binding threshold against `coherence`:
//     theta = mix(width, 1 - width, fract(seed * 61))     (so coherence 1 binds every particle
//     b     = smoothstep(theta - width, theta + width, coherence)   and coherence 0 binds none)
//     accel += b * (K * (proj - p) - 2 * 0.55 * sqrt(K) * v),   K = strength * (18 + 70 * coherence^2)
// where proj = p - d * grad(d) is the SDF's projection (tetrahedral differences, 4 evaluations of the
// packed program in the object's local space). A coherence DROP between two frames releases the
// matter it unbinds with an impulse of `release` along the surface normal; `flow` adds the system's
// curl noise projected into the tangent plane. The SDF object is never drawn by this: a latent is
// typically an invisible object (`visible: false`). Absent (empty `sdf`) = off, and the particle
// pipeline does not dispatch the pass at all, so the system is byte-identical to one without it.
// The name must resolve at load (Composition refuses the scene otherwise; ADR-704's precedent).
// ---- ADR-1146: tendons ---------------------------------------------------------------------------
// A latent with `tendons` binds its matter to authored skeleton curves instead of the SDF's zero set: the meso
// scale of THE ASTRAL FORGE (prototype sim.wgsl role 6). Each particle rides one curve at a time: its curve
// parameter is u = fract(phase + rate t), rate = speed / the curves' mean length, so the matter STREAMS along
// the curves; the curve is chosen by a hash of (particle, generation = floor(phase + rate t)). A fresh
// generation's binding ramps in over `ramp` of u (the matter flies in from wherever the last curve left it),
// and crossing u = 0.97 throws it off the end with `spray` (the curve's end sprays matter into the field).
// The curves are in the latent SDF object's local space (its transform carries them); the tree is not read.
inline constexpr int kMaxTendonCurves = 32;
inline constexpr int kMaxTendonPoints = 64;   // authored points per curve
inline constexpr int kTendonSamples = 16;     // each curve resampled to this many points by arc length
struct ParticleTendons {
    std::vector<std::vector<glm::vec3>> curves; // 2..kMaxTendonPoints points each; empty = off
    float speed = 0.6f;      // local units per second along a curve
    float stiffness = 40.0f; // the spring to the moving point on the curve
    float spray = 3.0f;      // m/s thrown off a curve's end
    float ramp = 0.12f;      // the share of a pass over which the binding ramps in
    [[nodiscard]] bool active() const { return !curves.empty(); }
};

// ---- ADR-1148: the collapse heat front ----------------------------------------------------------------
// Matter a coherence drop releases (ADR-1140) is heated only where a FRONT expanding from `origin` (latent-local)
// at `speed` (local units per second, from the moment the coherence starts to fall) passes it:
// heat += release * inject * (0.5 + h) * exp(-((|p - o| - r) / width)^2), r = speed * since. Heat decays as
// exp(-decay dt). A flake system shows it as sparks: a `fraction` of its plates glow heatColor(heat) * gain.
// The particle's heat lives in its record's trail-write lane, so a heated system cannot also have trails.
struct ParticleHeat {
    bool enabled = false;
    glm::vec3 origin{0.0f}; // latent-local
    float speed = 30.0f;
    float width = 0.9f;
    float inject = 0.8f;
    float decay = 3.0f;
    float fraction = 0.045f;
    float gain = 1.4f;
};

struct ParticleLatent {
    std::string sdf;          // the SdfObject's name; empty = off
    float coherence = 1.0f;   // 0..1, the binding level
    float width = 0.08f;      // the binding curve's half width (0.005..0.5)
    float strength = 1.0f;    // multiplies the spring stiffness K (0 = no pull)
    float flow = 0.0f;        // tangential migration of bound matter (curl in the tangent plane)
    float release = 12.0f;    // speed (m/s per unit of unbinding) a coherence drop throws matter at
    // ADR-1155: refresh the projection (the four SDF taps) on one step in `stagger` (1..4; 1 = every step, as it
    // always was); in between a particle springs toward the surface point it stored in its record's `home` lane.
    int stagger = 1;
    ParticleTendons tendons;  // ADR-1146: bind to curves instead of the zero set
    ParticleHeat heat;        // ADR-1148: the release front's heat
    [[nodiscard]] bool active() const { return !sdf.empty(); }
};

// ---- ADR-1147: shards -----------------------------------------------------------------------------------
// A flake system's NEAR bound plates drawn as lit geometry, after THE ASTRAL FORGE prototype's shards.wgsl: an
// irregular four-cornered sliver (a fan of four triangles) in the plate's plane, with micro-grooves across it
// and a bevelled rim that catches the bands, depth-tested and resting on the surface. Candidates are every 4th
// slot; a candidate becomes a shard when it is bound (b > 0.3), its footprint exceeds `pixels`, it rests within
// 0.15 dist + 0.1 of the opaque surface, and its hash is under `fraction` (fewer as they grow); its flake is
// then not drawn.
struct ParticleShards {
    bool enabled = false;
    float pixels = 1.6f;    // footprint (px) above which a near plate resolves as a shard
    float fraction = 0.25f; // share of the candidates that resolve (scaled down as footprints grow)
    float size = 1.0f;      // shard radius as a multiple of the particle's size
    float grooves = 40.0f;  // micro-grooves per shard radius
    float bevel = 0.15f;    // the rim's share of the radius
};

// ---- ADR-1153: glint flakes ------------------------------------------------------------------
// With `shape2d: "flake"` every particle is a small metal plate, after THE ASTRAL FORGE prototype's
// flakes.wgsl: it reflects the scene's reflection-only bands (ADR-1151) and nothing else, so it is
// dark unless its normal sends a band toward the eye -- at any instant most of the dust is invisible
// and it glitters, the defence against "glowing dots". A free flake tumbles (`tumble` rad/s); a flake
// the latent binds (ADR-1140) takes the latent surface's normal (`latentNormal` of the way), so a formed
// patch flashes as one plate. A bound flake carries a temper film (`temper` nm, ADR-1143's tint) and is
// brighter (`bound`) than free dust (`free`); a small fraction (`sparkle`) are hot cores that always
// shine. The particle's colour curve is not used: its alpha curve still is. Absent = the defaults.
struct ParticleFlake {
    glm::vec3 metal{0.5f, 0.51f, 0.54f}; // the plates' normal-incidence reflectance (f0)
    float temper = 0.0f;                  // bound plates' oxide film, nm (20..90 is the temper sequence)
    float filmIor = 2.4f;
    float glint = 0.012f;                 // the plate's reflection lobe width (GGX alpha)
    float tumble = 0.4f;                  // free plates' tumble, radians per second
    float free = 0.2f;                    // brightness of free dust
    float bound = 0.85f;                  // brightness of fully bound plates (added to `free`)
    float latentNormal = 1.0f;            // 0..1: how much bound plates take the latent normal
    float sparkle = 0.008f;               // fraction of plates that are hot cores
    float sparkleGain = 0.6f;             // their radiance
    float fuse = 0.0f;                    // 0..1: how far fully bound plates fade into the surface they form
};

// ---- ADR-1141: a render-transient density volume ---------------------------------------------
// Each frame the live particles are splatted (trilinear cloud-in-cell, u32 fixed point, atomicAdd,
// so order-independent) into a resolution^3 grid over [boundsMin, boundsMax] (world space), blurred
// 3x3x3 (binomial) and resolved into an rgba16float 3-D texture whose r channel is
// weight * (blurred particles per cell). Owned by the particle renderer, never a Simulation grid:
// it is a picture of this frame's particles, not state. Off unless `enabled`.
constexpr int kMaxDensityResolution = 256; // 256^3: 64 MiB of u32 grid + 128 MiB of rgba16float
constexpr int kMinDensityResolution = 4;
constexpr std::uint32_t kDensityFixedScale = 1024; // u32 fixed point: 1/1024 of a particle
struct ParticleDensity {
    bool enabled = false;
    glm::vec3 boundsMin{-1.0f};
    glm::vec3 boundsMax{1.0f};
    int resolution = 128;
    float weight = 1.0f;
};
// GPU bytes one density volume costs: the u32 splat grid plus the rgba16float texture, plus (ADR-1150)
// its coarse max-occupancy grid.
[[nodiscard]] std::uint64_t densityMemoryBytes(int resolution);
// ADR-1150: the coarse occupancy grid's resolution, one texel per 8^3 block of the volume.
[[nodiscard]] constexpr int densityCoarseResolution(int resolution) { return (std::max(resolution, 1) + 7) / 8; }

struct ParticleSystem {
    std::string name = "particles";
    bool enabled = true;
    // ADR-1097: the node's importance (heroes inferred), read only by the live particle cull (ADR-1098).
    Importance importance = Importance::Normal;
    std::uint32_t capacity = 65536; // pool size; fixed after creation (renderer re-creates on change)
    std::uint32_t seed = 1;

    // Emitter
    EmitterShape shape = EmitterShape::Sphere;
    std::string spline;              // Spline shape: scene spline name
    glm::vec3 position{0.0f, 1.0f, 0.0f};
    glm::vec3 extent{0.5f};          // sphere radius (x), disc radius (x), box half extents
    float spawnRate = 2000.0f;       // particles per second (continuous)
    float burst = 0.0f;              // extra particles emitted this frame (impulse; reset by the caller)
    float lifetimeMin = 1.0f;
    float lifetimeMax = 3.0f;
    glm::vec3 direction{0.0f, 1.0f, 0.0f};
    float spread = 0.5f;             // 0 = along direction, 1 = full sphere
    float speedMin = 0.5f;
    float speedMax = 2.0f;

    // Forces
    glm::vec3 gravity{0.0f, -0.5f, 0.0f};
    float drag = 0.2f;               // per second
    float turbulence = 0.8f;         // curl-noise strength
    float turbulenceScale = 1.0f;    // noise frequency (1 / metres)
    float turbulenceSpeed = 0.3f;    // noise animation speed
    glm::vec3 attractorPosition{0.0f, 1.0f, 0.0f};
    float attractorStrength = 0.0f;  // > 0 pulls, < 0 pushes
    float attractorRadius = 3.0f;
    float orbit = 0.0f;              // tangential force around the attractor
    // Field forces (ADR-025): each entry samples a scene field at the particle position every
    // simulation step. Mode Velocity sets/adds the field vector to the velocity directly (scaled
    // by strength, blended by `mix` 0..1 = full replace), Force adds it as an acceleration,
    // Turbulence adds the field's vector scaled by strength like the built-in curl noise, and
    // Kill removes particles where the scalar sample >= 0.5. Scalar fields act along `axis`.
    // Emission spawns from a Field-shaped emitter when `emitField` is set (density-weighted, later).
    std::vector<FieldForce> fieldForces; // at most kMaxFieldForces

    // Appearance
    float sizeStart = 0.04f;         // world units
    float sizeEnd = 0.0f;
    glm::vec4 colorStart{1.0f, 0.6f, 0.2f, 1.0f};
    glm::vec4 colorEnd{0.4f, 0.1f, 1.0f, 0.0f};
    float emissive = 4.0f;           // HDR intensity multiplier
    ParticleBlend blend = ParticleBlend::Additive;
    // ADR-370: what a particle looks like. `Round` is the soft dot this system has always drawn and
    // is the default, so nothing that does not ask changes. `Leaf` draws an oriented, tumbling card
    // with a pointed-ellipse silhouette -- because the brief's falling leaves must not read as
    // "generic glowing dots", and a round additive blob is exactly that.
    ParticleShape shape2d = ParticleShape::Round;
    float tumbleRate = 2.4f;  // radians per second the card spins about its long axis
    float leafAspect = 0.42f; // half-width over half-length; below 1 the card is longer than wide
    float twoSided = 0.45f;   // how much darker the card is edge-on, 0..1
    // ADR-370: how much of ADR-055's wind field this system catches. 0 is off and is the default,
    // so no existing particle system starts drifting.
    float windInfluence = 0.0f;
    // ADR-367: how far in front of a surface the billboard has fully faded in, in world units.
    // 0 is off and is the default, and "off" has to be the default because until ADR-367 this value
    // was read by no shader at all: every system in the repository was rendering as though it were
    // 0, so 0 is the only value that reproduces what those scenes already look like. The old 0.2
    // default was never a behaviour, it was a number the writer baked into every scene it saved.
    float softness = 0.0f;

    // ---- ADR-520: the air the camera carries ------------------------------------------------
    // Weather is not a box of particles somewhere in the world; it is everywhere, and what the
    // camera can see of it is a small moving slice. `volumeFollow` moves the emitter (and the wrap
    // bounds below) with the camera, per axis, 0..1 -- so rain authored as a 60 m box follows the
    // shot instead of being left behind by it, and a 40 k pool spends all of itself on what is
    // actually in frame. All zero is off and is what every existing system does.
    glm::vec3 volumeFollow{0.0f};
    // A particle that leaves the box (half extents `extent`, centred on the emitter) re-enters on
    // the opposite face instead of travelling on. This is what makes a *steady* fall possible: with
    // wrapping, lifetime stops being the thing that recycles a particle, so rain does not have to
    // fade in and out at the top and bottom of its life to hide the respawn. Pure function of
    // position, so it costs determinism nothing.
    bool volumeWrap = false;

    // ---- ADR-520: the ground ------------------------------------------------------------------
    CollisionResponse collision = CollisionResponse::None;
    float collisionHeight = 0.0f;     // world Y of the plane a particle collides with
    float collisionRestitution = 0.3f; // Bounce: the share of the normal speed kept
    // Splash: the reborn ring. One particle, not a burst, because the pool is fixed (ADR-015) and
    // spending eight slots on every impact would mean a downpour with an eighth of the drops. An
    // expanding ground ring is also what the eye actually reads as "something landed there" --
    // three additive dots flying up is not.
    float splashLifetime = 0.45f;   // seconds the ring lives
    float splashSize = 6.0f;        // the ring's final radius as a multiple of the drop's size
    float ringThickness = 0.22f;    // ring wall as a fraction of its radius; 1 = a filled disc

    // ---- ADR-520: layered scale ---------------------------------------------------------------
    // The per-particle size multiplier used to be a hard-coded mix(0.7, 1.3, r): uniform, and
    // uniform randomness is the brief's §82 failure by name. `sizeSkew` is the exponent on the
    // uniform sample, so > 1 gives many small and few large -- which is what a real population of
    // drops, flakes, motes and embers looks like. variance 0.3 / skew 1 is exactly the old
    // expression, so nothing that does not ask changes.
    float sizeVariance = 0.3f;
    float sizeSkew = 1.0f;
    // ...and scale, in a falling population, means SPEED. A raindrop's terminal velocity goes with
    // the square root of its radius; a big flake flutters down slower than a small dense one. With
    // one `drag` for the whole system every particle reaches the same terminal velocity and falls
    // in lockstep, which is the "identical particle motion" the quality bar names -- and no amount
    // of turbulence hides it, because turbulence perturbs a speed it does not vary.
    //
    // `dragSizeBias` blends the system's drag towards `drag / size`, so a particle drawn large by
    // `sizeVariance` is also drawn fast, and the two variations are correlated the way they are in
    // the world rather than independent the way two random numbers are. 0 is off and is exactly
    // what every existing system does.
    float dragSizeBias = 0.0f;

    // ---- ADR-520: the flash -------------------------------------------------------------------
    // A per-particle brightness oscillation. `pulseSync` is the whole reason this is one feature
    // and not two: at 0 every particle blinks on its own phase, which is an ember bed; at 1 they
    // all blink together, which is a firefly chorus. `pulseSharpness` is the exponent that turns
    // the sine into a brief flash. Rate 0 is off.
    float pulseRate = 0.0f;
    float pulseDepth = 0.8f;
    float pulseSync = 0.0f;
    float pulseSharpness = 1.0f;

    // ---- ADR-520: clustering and hovering -----------------------------------------------------
    // Spawn positions drawn from `clusterCount` centres rather than uniformly over the emitter.
    // A cluster centre is a pure function of its index, so it is the same place every frame and
    // the clustering persists instead of dissolving into the uniform field it was drawn from.
    // 0 = off (uniform), which is what every existing system does.
    std::uint32_t clusterCount = 0;
    float clusterRadius = 1.0f;
    // The dart-and-hover cycle. While paused a particle is heavily damped, so it drifts almost
    // still; between pauses it moves at whatever the forces give it. Rate 0 is off.
    float pauseRate = 0.0f;
    float pauseFraction = 0.5f;

    // ---- Scatter-anchored clusters -----------------------------------------------------------
    // The clusters above with their centres taken from real scatter instances instead of from
    // `clusterRand` (see ScatterAnchor). `clusterCount` is then the most anchors used at once
    // (at most kMaxScatterAnchors) and `clusterRadius` the spawn jitter round each one, and
    // `spawnRate` is the rate with the table full: it scales with the anchors actually in range,
    // so a tree's swarm is as dense with three trees nearby as with sixty.
    ScatterAnchor scatterAnchor;

    // ---- ADR-520: catching the light ----------------------------------------------------------
    // Dust is not visible because it is bright; it is visible because it is BETWEEN you and a
    // light. `scatterStrength` multiplies the particle by a Henyey-Greenstein phase function of
    // the angle between the view ray and the key light, so the same motes are nearly invisible
    // across the light and blaze when you look into it. 0 is off.
    float scatterStrength = 0.0f;
    float scatterAnisotropy = 0.72f; // HG g; 0 isotropic, -> 1 sharply forward

    // ---- ADR-520: where it is allowed to exist ------------------------------------------------
    // A scalar FieldSpec sampled at the spawn position: the spawn survives with probability equal
    // to the sample. Soft-edged by construction, which is what a weather front needs -- a Kill
    // force gives a hard wall of rain with nothing in front of it, and a front arrives gradually.
    // Empty = no mask. A name the scene does not define is reported by validateParticleSystem's
    // caller, never silently ignored.
    std::string emitMaskField;

    // Lifetime curves (ADR-040). Empty (fewer than two keys) = the linear ramp above.
    ParticleCurve sizeCurve;         // world units; replaces mix(sizeStart, sizeEnd)
    ParticleColorCurve colorCurve;   // rgb; replaces mix(colorStart.rgb, colorEnd.rgb)
    ParticleCurve opacityCurve;      // alpha; replaces mix(colorStart.a, colorEnd.a)

    // ---- velocity-aligned stretching (ADR-040) -------------------------------------------
    // The billboard grows along the screen projection of the simulated velocity by
    // particleStretchLength(); its width stays `size`, so slow particles stay round and fast
    // ones read as streaks. Free in memory: no history, one vertex-shader branch.
    float velocityStretch = 0.0f;    // 0 = always round; 1 = one shutter's worth of travel
    float stretchMax = 0.25f;        // world-unit cap on the added length
    float stretchMin = 0.0f;         // added length below this is dropped (slow = round)

    // ---- trails / ribbons (ADR-040) -------------------------------------------------------
    // Opt in per system: memory is capacity * (trailLength - 1) * 16 bytes and
    // validateParticleSystem() refuses anything over kMaxTrailBytes.
    bool trailEnabled = false;
    std::uint32_t trailLength = 16;  // ribbon points including the live head; 2..kMaxTrailPoints
    std::uint32_t trailStride = 1;   // record a history point every N simulation steps
    float trailWidth = 1.0f;         // head half-width as a multiple of the particle size
    float trailTaper = 0.0f;         // tail half-width as a fraction of the head's
    float trailFade = 0.0f;          // tail alpha as a fraction of the head's
    glm::vec3 trailTint{1.0f};       // tail colour multiplier (head is the particle colour)

    // ---- atmosphere coupling (ADR-040) ----------------------------------------------------
    // fogCoupling scales how much of the volumetric transmittance to the particle's own depth
    // it receives (1 = fully in the fog, 0 = the old behaviour). volumeGlow > 0 injects the
    // system's emissive light into the volume march as one aggregate sphere, so sparks light
    // the dust around them; the coupling is one-directional (the volume never affects the sim).
    float fogCoupling = 1.0f;
    float volumeGlow = 0.0f;
    // ADR-2127: drawn AFTER the Environment renderers (the cloud march), still depth-tested against the opaque scene.
    // A particle writes no depth, so the clouds -- marched later against the depth buffer -- composite a cloud BEHIND
    // a spark over it as if the spark were not there (Neon Dreams' fireworks sank into the cloud bank behind them).
    // On, the system is drawn over the clouds: right for sparks in clear air in front of cloud, wrong for a system
    // inside or behind cloud (it would show through). Off (the default) is the old order.
    bool overClouds = false;
    // ADR-1140 / ADR-1141.
    ParticleLatent latent;
    ParticleDensity density;
    ParticleFlake flake; // ADR-1153 (read only when shape2d is Flake)
    ParticleShards shards; // ADR-1147 (flake systems only)
};

// The length the billboard gains along its velocity, in world units. The shader computes exactly
// this (shaders/particles.wgsl `stretchLength`); tests check them against each other.
// `shutterSeconds` is the camera's open time: shutterAngle / 360 * frame duration (ADR-037).
[[nodiscard]] float particleStretchLength(float speed, float shutterSeconds, const ParticleSystem& s);

// History points actually kept per particle (trailLength - 1; 0 when trails are off).
[[nodiscard]] std::uint32_t trailHistoryPoints(const ParticleSystem& s);
// Bytes the history ring costs for this system (0 when trails are off).
[[nodiscard]] std::uint64_t trailMemoryBytes(const ParticleSystem& s);

// ADR-2393: the spawn ring. A spawn's slot and its draw order are functions of the TIMELINE, not of the pool's history.
//
// A system's pool is a ring in birth order: spawn n since the song began (n = S + k, S the cumulative spawn count before
// the frame, k the spawn's index in the frame) takes slot n mod capacity, and its randomness hashes (seed, the frame's
// timeline nonce, k). S is the sum of `particleEmitCount` over every earlier frame, and `particleEmitCount` is a function
// of the timeline (ADR-360), so a render that starts mid-film computes S on the CPU and has the same slots, seeds and draw
// order as a render from 0.

// The pool the renderer allocates for `s` (ADR-015): its capacity clamped to 64 .. 4 Mi slots.
[[nodiscard]] std::uint32_t particlePoolCapacity(const ParticleSystem& s);

// How many spawns the frame at `renderTime` (whose step is `deltaTime`) owes system `s` -- the ONE spelling of this
// arithmetic: the GPU emit path (ParticleRenderer::update) and the CPU prefix sum both call it. A rate owes
// floor(rate * t) - floor(rate * (t - dt)) (ADR-360), `rate` being spawnRate times `rateScale` (the quality tier's spawn
// scale, times a scatter-anchored system's table fill); the standing `burst` is added whole; the total is clamped to the
// pool's capacity. A first tick (dt = 0) owes no rate. Zero for a system that is not enabled.
[[nodiscard]] std::uint32_t particleEmitCount(const ParticleSystem& s, double renderTime, double deltaTime,
                                              double rateScale);

// The spawns of one system, frame by frame: the running total S, and the spawns the pool had no free slot for. Both the
// renderer (per pool) and a render job's CPU pass over the frames before a range use it, so a range's count is the
// count a render from 0 has.
//
// Coordinator ruling 2026-12-07 (supersedes the plan's "oldest die early"): a spawn never overwrites a slot whose
// occupant could still be alive. A particle lives at most `lifetimeMax`, so the slots NOT provably free at `time` are
// the spawns born within the last `lifetimeMax`; a frame emits `min(owed, capacity - those)` and the rest are WITHHELD
// (the newest are not born, as when the pool was full before the ring). That count is a function of the ledger alone,
// so it is a pure function of the timeline: a range that is handed the ledger agrees with a render from 0.
class SpawnLedger {
public:
    // Spawns that would overwrite a slot whose previous occupant could still be alive at `time`: the free headroom.
    [[nodiscard]] std::uint32_t headroom(double time, std::uint32_t capacity, double lifetimeMax) const;
    // Records `count` spawns at `time` (already clamped to the headroom). `lifetimeMax` prunes the window.
    void add(double time, std::uint32_t count, double lifetimeMax);
    // Records `n` spawns the pool had no free slot for.
    void withhold(double time, std::uint32_t n) {
        if (n > 0) {
            withheld_ += n;
            if (firstWithheld_ < 0.0) {
                firstWithheld_ = time;
            }
        }
    }
    // S: the spawns recorded so far.
    [[nodiscard]] std::uint64_t total() const { return total_; }
    // The slot the next spawn takes.
    [[nodiscard]] std::uint32_t firstSlot(std::uint32_t capacity) const {
        return capacity == 0 ? 0u : static_cast<std::uint32_t>(total_ % capacity);
    }
    [[nodiscard]] std::uint64_t withheld() const { return withheld_; }
    [[nodiscard]] double firstWithheldTime() const { return firstWithheld_; } // negative when none
    // The system was emptied (disabled, culled): nothing born before is alive; S carries on.
    void forgetWindow() {
        recent_.clear();
        emptiedAt_ = total_;
    }

private:
    std::uint64_t total_ = 0;
    std::uint64_t emptiedAt_ = 0; // spawns before this index are dead (the pool was emptied)
    std::uint64_t withheld_ = 0;
    double firstWithheld_ = -1.0;
    // (time, cumulative spawns after that frame), oldest first, pruned to the window one lifetime wide.
    std::deque<std::pair<double, std::uint64_t>> recent_;
};

// ADR-2393: the pool's overflow rule, checked on the standing values. More than `capacity` spawns, bursts included, within
// one `lifetimeMax` window cannot all be born: the newest are withheld (ADR-2393, coordinator ruling 2026-12-07). This
// checks rate * lifetimeMax plus one frame's standing burst against the capacity -- stricter than ADR-040's
// rate x lifetime < capacity. Returns the warning text, empty when the system fits. It warns and never refuses: an
// over-budget system still loads and renders (the Particle VFX Lab's `saturated` overflows on purpose). The real count over
// the timeline is the SpawnLedger's.
[[nodiscard]] std::string particleRingBudgetWarning(const ParticleSystem& s);

// Rejects systems the renderer cannot honour: an out-of-range trail length or stride, a curve
// with too many or unsorted keys, and above all a trail buffer over kMaxTrailBytes.
[[nodiscard]] Result<void> validateParticleSystem(const ParticleSystem& s);
// ADR-1140 / ADR-1141: the latent and density blocks' own ranges (the reader refuses a file that
// breaks them). Cross-object references -- the latent's SDF, a density consumer's system -- are the
// Composition's to check, because only it knows what else the scene holds.
[[nodiscard]] Result<void> validateLatentAndDensity(const ParticleSystem& s);

// Registers "particles/<name>/<field>" parameters for the modulatable fields and returns
// handles; applyParticleParameters() copies their finals back into the system each frame.
struct ParticleParameters {
    params::Parameter<float>* spawnRate = nullptr;
    params::Parameter<float>* burst = nullptr;
    params::Parameter<float>* lifetime = nullptr;      // scales lifetimeMin/Max
    params::Parameter<float>* speed = nullptr;         // scales speedMin/Max
    params::Parameter<glm::vec3>* direction = nullptr; // the way new particles set off
    params::Parameter<float>* spread = nullptr;
    params::Parameter<glm::vec3>* position = nullptr;
    // Absolute, and seeded from the scene -- not a multiplier. See the note on
    // `particleExtentFromRadius` below for why this one is not in the `lifetime`/`speed`/`size`
    // family it used to sit in.
    params::Parameter<glm::vec3>* extent = nullptr;
    params::Parameter<glm::vec3>* gravity = nullptr;
    params::Parameter<float>* drag = nullptr;
    params::Parameter<float>* turbulence = nullptr;
    params::Parameter<float>* turbulenceScale = nullptr;
    params::Parameter<float>* turbulenceSpeed = nullptr;
    params::Parameter<glm::vec3>* attractorPosition = nullptr;
    params::Parameter<float>* attractorStrength = nullptr;
    params::Parameter<float>* orbit = nullptr;
    std::array<params::Parameter<float>*, kMaxFieldForces> fieldStrength{}; // fieldForce/<slot>/strength
    params::Parameter<float>* size = nullptr;          // scales sizeStart/End
    params::Parameter<glm::vec4>* colorStart = nullptr;
    params::Parameter<glm::vec4>* colorEnd = nullptr;
    params::Parameter<float>* emissive = nullptr;
    params::Parameter<float>* softness = nullptr; // ADR-367
    params::Parameter<float>* windInfluence = nullptr; // ADR-370
    params::Parameter<float>* tumbleRate = nullptr; // ADR-370
    params::Parameter<float>* leafAspect = nullptr;
    params::Parameter<float>* twoSided = nullptr;
    params::Parameter<float>* stretch = nullptr;    // scales velocityStretch (ADR-040)
    params::Parameter<float>* trailWidth = nullptr; // scales trailWidth (ADR-040)
    // ADR-520. All absolute, not multipliers: each of these is a thing an artist points at in the
    // picture ("make them blink faster", "make the motes catch more light"), and a multiplier over
    // a rest value is not what that request means.
    params::Parameter<float>* collisionHeight = nullptr;
    params::Parameter<float>* splashSize = nullptr;
    params::Parameter<float>* sizeVariance = nullptr;
    params::Parameter<float>* sizeSkew = nullptr;
    params::Parameter<float>* dragSizeBias = nullptr;
    params::Parameter<float>* pulseRate = nullptr;
    params::Parameter<float>* pulseDepth = nullptr;
    params::Parameter<float>* pulseSync = nullptr;
    params::Parameter<float>* pulseSharpness = nullptr;
    params::Parameter<float>* clusterRadius = nullptr;
    params::Parameter<float>* pauseRate = nullptr;
    params::Parameter<float>* pauseFraction = nullptr;
    params::Parameter<float>* scatterStrength = nullptr;
    params::Parameter<float>* scatterAnisotropy = nullptr;
    params::Parameter<bool>* enabled = nullptr;
    // ADR-1140: registered only when the system has a latent block (latent/coherence, strength,
    // flow, release, width); ADR-1141: density/weight only when it has a density volume.
    params::Parameter<float>* latentCoherence = nullptr;
    params::Parameter<float>* latentStrength = nullptr;
    params::Parameter<float>* latentFlow = nullptr;
    params::Parameter<float>* latentRelease = nullptr;
    params::Parameter<float>* latentWidth = nullptr;
    params::Parameter<float>* tendonSpeed = nullptr; // ADR-1146
    params::Parameter<float>* heatInject = nullptr;  // ADR-1148
    params::Parameter<float>* heatSpeed = nullptr;
    params::Parameter<float>* shardFraction = nullptr; // ADR-1147
    params::Parameter<float>* shardPixels = nullptr;
    params::Parameter<float>* densityWeight = nullptr;
    // ADR-1153: registered only for a flake system.
    params::Parameter<float>* flakeTemper = nullptr;
    params::Parameter<float>* flakeGlint = nullptr;
    params::Parameter<float>* flakeTumble = nullptr;
    params::Parameter<float>* flakeFree = nullptr;
    params::Parameter<float>* flakeBound = nullptr;
    params::Parameter<float>* flakeSparkle = nullptr;
    params::Parameter<float>* flakeFuse = nullptr;
};

// The extent a radius typed in metres means, keeping the emitter's authored proportions.
//
// `extent` is one field with three meanings (sphere radius, disc radius, box half-extents), and a
// panel offers one number for it. Writing that number into all three components would turn a
// 30 x 18 x 4 box of dust into a cube the first time anybody touched the slider, so the other two
// follow `x` in the ratio the scene authored them in. The proportions are authorship; the size is
// what the person at the slider is changing.
//
// Here rather than in the panel because the panel is not testable (ADR-182 wants an arm that can
// fail, and an ImGui call is not one); this is the whole of what the control does to a number.
[[nodiscard]] glm::vec3 particleExtentFromRadius(const glm::vec3& authored, float radius);

ParticleParameters registerParticleParameters(params::ParameterSet& params, const ParticleSystem& system);
// Writes finals into `system` using `rest` (the values at registration) for the scaled fields.
void applyParticleParameters(const ParticleParameters& p, const ParticleSystem& rest, ParticleSystem& system);

} // namespace avgen::scene
