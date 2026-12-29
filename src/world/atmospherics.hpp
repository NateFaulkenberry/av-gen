#pragma once

// Atmospheric effects (ADR-230): a celestial phenomenon in the sky, rather than a wave travelling
// through the ground.
//
// ADR-207 gave the engine one answer for "a spatial phenomenon with a source, a propagation
// geometry, a speed, an appearance and a lifetime": resolve it on the CPU once per frame into a
// fixed-size record and evaluate it per fragment in the shared *surface* shader. That answer is
// right for a beam crossing a valley and wrong for a comet, for one reason that is not negotiable:
// **the surface shader only runs where there is a surface.** The sky has none. A comet, an aurora,
// a meteor shower and a lightning sheet are all things you see *instead of* geometry, and none of
// them can be an additive term on a fragment that was never shaded.
//
// So this file shares ADR-207's *model* and replaces its *rendering path*. It reuses
// `world::Activation`, `world::Timing` and `world::Sparkle` outright -- lifecycle, gating on the
// director's cut, delay/fade/lifetime/repeat and the twinkle controls are the same questions with
// the same answers -- and adds two `kind`s whose geometry is a **view ray**, evaluated in
// `shaders/atmosphere_fx.wgsl` from a direction-space draw that sits at the far plane.
//
// Four decisions are load-bearing.
//
// **Resolution is a pure function of the transport second**, exactly as ADR-207 requires.
// `resolveAtmosphericEffects` reads no frame counter, no wall clock and no previous frame. A
// comet's position is `C(a(t))` for an arc length `a` that is a closed-form function of `t`, so an
// offline render of second N is byte-identical to a realtime playthrough of second N (ADR-091).
//
// **A comet is a curve in the world, not a streak on the screen.** Its trajectory is authored in
// sky coordinates -- an azimuth and elevation to launch from, one to fly to, and a distance -- and
// flown as a **great-circle arc at that distance**, bowed by an optional lift and curvature.
//
// The arc matters, and a straight chord between the two points does not work. A chord between two
// points on a sphere passes through the interior, so a comet on one dives towards the anchor and
// its *apparent* elevation swings far outside the two numbers that were authored: the first
// implementation launched at 31 degrees, aimed at 5, and passed overhead at 49, which put it out of
// frame. On an arc the distance is constant, so a camera near the anchor sees the azimuth and
// elevation interpolate between exactly what was typed -- which is the difference between a control
// and a suggestion.
//
// The shader integrates the view ray against that curve, so the comet has real parallax: crossing
// Glowmere's valley moves it against the stars, which is the difference between a celestial object
// and a texture sliding across the sky.
//
// **An aurora is a set of vertical cylinders, not a plane.** The ray is intersected with K shells
// at stepped radii; the hit's azimuth and height index a curtain whose top is driven by the audio
// spectrum. Stepping the radii is what gives the layers parallax against each other, and putting
// the base at a world height is what makes terrain silhouette it -- the sky draw is depth-tested,
// so a ridge in front of the aurora occludes it with no horizon seam to author.
//
// **Audio reaches it the way audio reaches everything else.** Scalar response -- height, brightness,
// flow speed, beat pulse -- is a `ModRoute` onto `atmos/<name>/<property>`, because that is the rule
// `world/effect_params.hpp` states and a second reaction system is a second thing to debug. The one
// deliberate exception is the **spectrum vector**: a curtain whose shape is a frequency spectrum
// needs sixteen numbers across the sky, and a scalar route cannot carry a vector. Those sixteen
// bins ride in `EffectContext::spectrum`, filled by the engine from the same
// `analysis::AnalysisFrame` every other consumer reads, and are documented as the exception rather
// than smuggled in as a second analyzer.

#include "core/error.hpp"
#include "core/tornado.hpp"
#include "core/vortex.hpp"
#include "world/effects/effect_kind.hpp"
#include "world/effects/effect_timing.hpp"
#include "world/effects/field_bus.hpp"

#include <glm/glm.hpp>
#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <span>
#include <utility>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::world {

// How many of each reach the GPU at once. Comets are six because a "burst" in §3.5 of the brief is
// a handful launched together and six is what a sky holds before they stop reading as events;
// auroras are two because the only reason to have a second one is to cross-fade between two colour
// presets, which §7 asks for by name. Both are per-fragment loop bounds, so both are small on
// purpose. See ADR-230's revisit triggers before raising either.
inline constexpr std::size_t kMaxGpuComets = 6;
inline constexpr std::size_t kMaxGpuAuroras = 2;

// The number of spectrum bins an aurora's curtain shape is drawn from. Sixteen is the smallest
// count that still reads as a *spectrum* rather than as five bands smoothed: it survives the
// mirroring across the sky (below) with eight distinct features per side, which is about what a
// curtain can show before the folds hide it.
inline constexpr std::size_t kAuroraBands = 16;

// ---- the kinds ---------------------------------------------------------------------------------

// The effect kinds moved to `world/effects/effect_kind.hpp` (ADR-702): the enumeration names every
// effect TYPE, not only the sky and medium ones this file implements.

// What the effect is anchored to. A comet anchored to the World has honest parallax and can leave
// frame; one anchored to the Camera keeps its place in the sky however far the camera travels,
// which is what a music video wants when the shot has to contain the event. Both are pure functions
// of time, because the camera is a baked track (ADR-075).
enum class SkyAnchor : std::uint8_t {
    World,  // a fixed world point; the effect has full translation parallax
    Camera, // the camera's eye; the effect keeps its bearing and distance, and still has rotation parallax
};
[[nodiscard]] const char* skyAnchorName(SkyAnchor a);
[[nodiscard]] std::optional<SkyAnchor> skyAnchorFromName(std::string_view name);

// §6: how much of the phenomenon lands on the ground below. Deliberately three words rather than a
// float, because the question an artist asks is "should this light the valley" and the honest
// answers are no, a little, and yes. Each maps to a multiplier over the authored illumination.
enum class GroundGlow : std::uint8_t { Off, Subtle, Strong };
[[nodiscard]] const char* groundGlowName(GroundGlow g);
[[nodiscard]] std::optional<GroundGlow> groundGlowFromName(std::string_view name);

// ---- shared pieces -----------------------------------------------------------------------------

// Procedural hue cycling, shared by both kinds. The same construction ADR-207 chose and for the
// same reason: a cosine palette over a *distance* is a hue ramp through the phenomenon rather than
// a list of colours somebody typed, and because it is a function of position and of a phase that
// came from the transport clock, it cannot shimmer. `scale` is cycles per unit of the kind's own
// parameter -- metres along a comet's tail, turns of azimuth across an aurora.
struct SkyRainbow {
    bool enabled = false;
    float speed = 0.22f;      // cycles per second the ramp slides through the phenomenon
    float scale = 1.1f;       // cycles across it; under ~1 the whole thing is one hue at a time
    float hueOffset = 0.0f;   // where the ramp starts, so two comets can be different colours
    float saturation = 0.85f;
    float brightness = 1.0f;
    [[nodiscard]] Result<void> validate() const;
};

// §6. `color` is a radiance, `intensity` scales it, and the three-word `GroundGlow` scales that
// again -- so switching Strong -> Subtle does not lose the colour somebody chose.
struct GroundIllumination {
    GroundGlow mode = GroundGlow::Off;
    glm::vec3 color{0.35f, 0.85f, 1.0f};
    float intensity = 0.6f;
    float radius = 220.0f;   // metres; a comet's pool of light on the ground. Ignored by an aurora,
                             // whose illumination is hemispheric by construction.
    float falloff = 2.0f;    // exponent on the radial fade
    [[nodiscard]] Result<void> validate() const;
};

// ---- comets ------------------------------------------------------------------------------------

// Where a comet flies. Authored in sky coordinates because that is the frame an artist composes in:
// "come in high on the left, exit low behind the ridge" is two azimuth/elevation pairs, and the
// same numbers give the same picture in any scene, whereas a world coordinate is a number you have
// to re-derive every time the terrain changes.
//
// Azimuth is degrees clockwise from +Z (so 0 looks along +Z, 90 along +X); elevation is degrees
// above the horizon. The two directions are taken from the anchor at `distance` metres, which puts
// both ends on a sphere -- and the bow below lifts the middle off the chord.
struct CometPath {
    SkyAnchor anchor = SkyAnchor::World;
    glm::vec3 anchorPosition{0.0f}; // SkyAnchor::World; ignored for Camera

    float startAzimuth = -70.0f;
    float startElevation = 34.0f;
    float endAzimuth = 55.0f;
    float endElevation = 9.0f;
    float distance = 2600.0f;   // metres from the anchor: how far away the comet flies, and so how
                                // much translation parallax it has

    float travelSeconds = 7.0f; // how long the crossing takes, which is what a sequencer authors
    float speedScale = 1.0f;    // a multiplier over that, so a route can drive speed
    // 0 = constant speed. Above 0 the comet accelerates through the crossing (it covers the second
    // half faster), below 0 it decelerates. Applied as a reparameterisation of progress, so the
    // start and end points do not move.
    float acceleration = 0.0f;

    // Both bows are metres at the midpoint, perpendicular to the great circle: `curvature` out of
    // its plane, `arcLift` towards the zenith. They are applied to the *direction* and renormalised,
    // so a bowed comet is still at `distance` and still behaves like a thing in the sky.
    float curvature = 0.0f;
    float arcLift = 180.0f;
    [[nodiscard]] Result<void> validate() const;
};

// What a comet looks like. Every radiance here is scene-linear and unclamped: Glowmere's bloom
// threshold is 1.0 in exposed units, so a core intensity of 18 is what makes a comet read as a
// light source rather than as a bright patch.
struct CometAppearance {
    glm::vec3 coreColor{0.55f, 1.0f, 1.0f};
    float coreIntensity = 18.0f;
    float headSize = 26.0f;       // metres of the emissive core's radius

    glm::vec3 haloColor{0.20f, 0.75f, 1.0f};
    float haloIntensity = 2.2f;
    float haloSize = 150.0f;      // metres; the soft atmospheric glow around the head

    glm::vec3 tailColor{0.45f, 0.35f, 1.0f};
    float tailIntensity = 4.5f;
    float tailLength = 900.0f;    // metres of trail behind the head
    float tailWidth = 70.0f;      // metres at the far end; the near end is the head's radius
    float tailFalloff = 1.9f;     // exponent on the fade towards the tail's end

    // Flowing wisps: the trail is displaced by world-anchored noise, which is what stops it reading
    // as a swept cone. World-anchored on purpose -- the displacement is a function of the *world
    // position* of the trail point, so it does not crawl when the camera moves.
    float wispAmount = 55.0f;     // metres of lateral displacement at the tail's end
    float wispScale = 0.0024f;    // cycles per metre of the displacement noise
    float flowSpeed = 0.35f;      // how fast the wisps drift, in cycles per second

    [[nodiscard]] Result<void> validate() const;
};

struct Comet {
    CometPath path;
    CometAppearance appearance;
    // Glowing fragments shed along the trail. Cells are indexed by **absolute arc length from the
    // launch point**, so a fragment sits at a fixed world position and is left behind as the head
    // moves on -- which is both what a comet actually does and the only indexing that cannot crawl.
    Sparkle sparkle;
    SkyRainbow rainbow;
    [[nodiscard]] Result<void> validate() const;
};

// ---- aurora ------------------------------------------------------------------------------------

struct AuroraShape {
    SkyAnchor anchor = SkyAnchor::Camera; // an aurora surrounds the viewer; Camera is the honest default
    glm::vec3 anchorPosition{0.0f};

    float curtainCount = 3.0f;   // shells, 1..5. Each is one more ray/cylinder solve per pixel.
    float radius = 5200.0f;      // metres to the nearest shell
    float layerSpacing = 0.34f;  // each further shell is this much further out, as a fraction
    float baseHeight = -40.0f;   // world Y the curtains stand on. Below the valley floor, so the
                                 // bases are hidden behind terrain rather than ending in mid-air.
    float curtainHeight = 2600.0f; // metres from the base to a full-height curtain's top

    float waveAmplitude = 0.30f; // how much the top undulates, as a fraction of the height
    float waveScale = 2.4f;      // undulations around the full turn of azimuth
    float turbulence = 0.45f;    // fine distortion of the folds
    float complexity = 26.0f;    // vertical ray structure: striations per turn of azimuth
    float flowSpeed = 0.055f;    // how fast the whole curtain drifts, in turns per second
    float driftSpeed = 0.13f;    // how fast the internal folds churn
    float verticalSpeed = 0.07f; // how fast the fold pattern climbs

    // ADR-1641: ribbons. Off (the default), the curtains above. On, the aurora is a layer of sheets overhead
    // whose footprint is a folded curve on the ground plane (a domain-warped noise's mid-level line), marched as
    // `ribbonSteps` horizontal planes between the lower edges and the tops. Seen in perspective the curves sweep
    // and arch across the sky with bright lower rims and vertical rays rising from them. The curtain height,
    // colours, opacity, edge brightness, filaments, speeds and audio depths above all apply; the radius, layer
    // spacing, base height, waves and curtain count are the cylinders' and do nothing here.
    bool ribbons = false;
    float ribbonAltitude = 1800.0f;  // metres above the anchor the lower edges hang at
    float ribbonScale = 9000.0f;     // metres: the size of one fold of the footprint
    float ribbonWidth = 0.08f;       // how thin a sheet is, as a fraction of a fold
    float ribbonSwirl = 1.2f;        // how far the footprint is folded and swirled
    float ribbonEdge = 0.35f;        // how far the lower rim rises and falls, as a fraction of the curtain height
    float ribbonSteps = 48.0f;       // horizontal planes marched (8..128): more is smoother, each one a sample
    float ribbonDistance = 60000.0f; // metres: how far away a ribbon fades into the sky
    // ADR-1660: how much of the sky the ribbons fill (0..1). 0 is ADR-1641 exactly; 1 stands the sheets on the
    // footprint noise's mean level, where its level line winds through the whole sky instead of a few loops.
    float ribbonCoverage = 0.0f;
    // ADR-1664: an offset added to the folds' churn phase (`driftSpeed` x elapsed), in the same units: routable,
    // because it is a phase and not a speed -- a swell routed here churns the folds as it rises and back as it relaxes,
    // with no jump (a routed speed multiplies the whole elapsed time, so it jumps the pattern: E4). 0 is the ribbons
    // exactly.
    float ribbonChurn = 0.0f;
    // ADR-1652: a travelling pulse through the ribbons, for an accent such as the kick. One front, climbing from the
    // lower rims a curtain height up as `pulse` falls from 1 to 0 (front = 1 - pulse), brightening and widening the
    // sheets where it passes and fading with `pulse`. Route an envelope onto `pulse` (fast attack, a few hundred ms
    // of decay). 0 (the default) is the ribbons exactly as before; it does nothing on the curtains.
    float pulse = 0.0f;              // the front, 0..1 (route an envelope here)
    float pulseGain = 2.0f;          // how much brighter the sheets are at the front, at pulse 1 (0..16)
    float pulseThicken = 1.0f;       // how much wider the sheets are at the front, at pulse 1 (0..8)
    float pulseWidth = 0.15f;        // the front's width, in curtain heights (0.02..1)
    [[nodiscard]] Result<void> validate() const;
};

struct AuroraAppearance {
    // Bottom, middle and top. Three rather than two because an aurora's signature is a *vertical*
    // hue ramp -- green at the base through cyan to violet at the fading top -- and interpolating
    // two colours cannot produce it.
    glm::vec3 lowColor{0.15f, 1.0f, 0.55f};
    glm::vec3 midColor{0.20f, 0.85f, 1.0f};
    glm::vec3 topColor{0.65f, 0.30f, 1.0f};

    float intensity = 2.6f;
    float emission = 1.0f;       // how much of it reaches the bloom mask; 1 = all of it
    float opacity = 0.85f;       // how solid a curtain is against the stars behind it
    float edgeBrightness = 2.4f; // the bright lower rim, which is what makes a curtain read as one
    float filaments = 0.9f;      // fine luminous threads, the thing high frequencies drive
    float sparkle = 0.5f;        // glinting points within the curtain, on the same high band
    float horizonGlow = 0.55f;   // the broad wash above the horizon the curtains stand in
    [[nodiscard]] Result<void> validate() const;
};

// §4.2. These are **depths on an existing signal**, not an analyzer: each one scales how much the
// band already in the frame block moves its feature. The mapping the brief proposes is the default
// and every number is a parameter, which is the whole of "make them adjustable".
//
// ADR-939: `sensitivity` ("Audio response") is the master over EVERY term here -- the five band
// depths, the glints' depth and the spectrum's shape. Each term is multiplied by it as a distance
// from silence, so at 0 the aurora is exactly the aurora with no music playing, and at 1 every term
// is what its own depth says. It used to scale the five band depths only: turned to 0, the spectrum
// still set every curtain's top and the glints still followed the high band, so Glowmere Valley 3's
// sky kept the kick with its "master" off. Routes onto the aurora's parameters (the Effects card's
// "Beat response", the Modulation panel) are not in it: they are the project's, named where they are.
struct AuroraAudio {
    float bass = 0.85f;      // base movement and overall height
    float lowMid = 0.55f;    // curtain width and wave amplitude
    float mid = 0.45f;       // internal folds, shape complexity
    float high = 0.70f;      // fine filaments and edge motion
    float beat = 0.35f;      // the pulse on each beat
    // ADR-939: how much the high band brightens the glints (`AuroraAppearance::sparkle`). It was a
    // constant in the shader, so the glints followed the music with no control saying so; 1 is that
    // constant, which keeps every aurora that never set it exactly as it was.
    float glints = 1.0f;
    float sensitivity = 1.0f;// "Audio response": the master over all of the above and the spectrum
    // How much of the curtain's height comes from the *spectrum* rather than from a flat base.
    // 0 is an aurora that ignores the music's shape entirely and still answers its level through
    // the routes above; 1 is a full visualiser. With no music, or `sensitivity` 0, the spectrum is
    // flat at its middle, and the tops stand at the height that gives.
    float spectrumShape = 0.75f;
    [[nodiscard]] Result<void> validate() const;
};

struct Aurora {
    AuroraShape shape;
    AuroraAppearance appearance;
    AuroraAudio audio;
    SkyRainbow rainbow;
    [[nodiscard]] Result<void> validate() const;
};

// ---- the authored effect -----------------------------------------------------------------------

// One struct with both payloads rather than a variant: an effect changes kind when somebody picks a
// different preset, and a variant would throw away the settings of the kind they left. Both are
// small, both round-trip, and only the one `kind` names is ever read.
// ADR-387: the cosmic vortex as an authored instance rather than a singleton on `Environment`.
// Every field here was `Environment::Vortex` and means exactly what it did, which is what keeps
// §10's "the Tree of Life must look the same" true by construction rather than by re-tuning.
struct Vortex {
    // ADR-562: the geometry and motion half is `vortex::VortexField` itself, not a copy of its
    // twenty-four members.
    //
    // It used to be a copy, and the copy needed `world::vortexFieldOf` to turn one into the other --
    // twenty-four assignments that lived inside `rendering/volume_renderer.cpp` and nowhere else
    // until ADR-561 moved them into the library so a test could reach them. Composing removes the
    // conversion rather than relocating it: there is no second list of members to keep in step, and
    // a field gained by `VortexField` is gained here for free.
    //
    // `world::Tornado` arrived at this shape independently on `agent/tornado`, with no coordination
    // between the two branches, which is the strongest evidence available that it is the right one.
    vortex::VortexField field;

    // ---- appearance: what the picture does with the field ---------------------------------------
    //
    // Deliberately NOT in `VortexField`, and the split is ADR-388's: a particle asking which way the
    // medium is moving must not have to carry a colour ramp to find out. `density` and `emission`
    // are per-metre coefficients (ADR-374) and the march integrates them over its step length.
    float density = 0.45f;        // extinction PER METRE
    float emission = 1.0f;        // emissive density PER METRE
    float filaments = 0.9f;
    float spill = 2.5f;           // surface irradiance on what floats above it (ADR-379)
    // ADR-388: how much of the SCENE's light this medium scatters. 0 is the default and the default
    // is load-bearing -- ADR-371 measured that 1.0 at the shipped density returned mean luminance
    // 131 of 255 with the emission at zero, which is the flat haze ADR-358 refused to build.
    float scattering = 0.0f;
    float cometResponse = 0.0f;   // ADR-381
    float cometReach = 6.0f;
    glm::vec3 colorDeep{0.020f, 0.016f, 0.075f};
    glm::vec3 colorMid{0.050f, 0.085f, 0.230f};
    glm::vec3 colorAccent{0.090f, 0.320f, 0.420f};

    [[nodiscard]] bool active() const { return field.active(); }
    [[nodiscard]] Result<void> validate() const;
};


// ADR-580. A tornado, as authored.
//
// **The field is held by value rather than copied member for member**, which is the one place this
// departs from `Vortex` above, on purpose. `world::Vortex` restates all twenty-odd members of
// `vortex::VortexField` and `volume_renderer.cpp` rebuilds one from the other at the packing site;
// ADR-388 records the consequence -- `packVortex` had exactly one caller, the parity test, and the
// bytes the renderer actually uploaded had been assembled somewhere else. Two lists that must agree
// by hand is the defect ADR-392 counted nine instances of. One list cannot disagree with itself.
//
// So `field` is the geometry and the motion, and everything beside it is APPEARANCE: what the
// picture does with the field, which a particle asking which way the air is moving must not have
// to carry a colour ramp to find out (core/tornado.hpp says why at length).
struct Tornado {
    tornado::TornadoField field;

    // ADR-374's units, and they are not negotiable: `density` is an extinction coefficient PER
    // METRE and `emission` is an emissive density PER METRE. They are two knobs because they are
    // two physical quantities, and labelling them "opacity" and "glow" is how they got confused.
    float density = 0.06f;
    float emission = 0.0f;

    // How much of the SCENE's light this medium scatters -- and the default is 1, which is the
    // reverse of `Vortex::scattering` and is the reversal that makes this a tornado.
    //
    // ADR-371/374 denied the vortex the scene's lights after measuring what letting it in does: a
    // nebula four hundred metres below an island lit by that island's key came back a flat wash at
    // mean luminance 131 of 255 with its own emission at zero. That reasoning is about a
    // self-luminous object at a scale nothing in the scene could light. A tornado is the opposite
    // case -- a body of dust standing in the world at the world's scale -- and a storm column the
    // sun does not touch is the one thing that cannot read as one.
    //
    // It stays a coefficient rather than becoming a constant because the cosmic direction wants
    // the other end: a self-luminous storm on a black sky takes no key light at all.
    float scattering = 1.0f;

    // Thin medium takes the first colour, thick medium the second. Two rather than three because
    // the third -- the vortex's luminous `colorAccent` -- is a filament highlight on a nebula, and
    // a tornado's equivalent is the striations, which are geometry here rather than colour.
    glm::vec3 colorThin{0.62f, 0.60f, 0.58f};
    glm::vec3 colorThick{0.16f, 0.15f, 0.16f};

    [[nodiscard]] bool active() const { return field.active() && density > 0.0f; }
    [[nodiscard]] Result<void> validate() const;
};

// ---- values a kind declared in its own file keeps (ADR-500) ---------------------------------------

// ADR-500. The three kinds that predate the registry keep their typed structs above -- `Comet`,
// `Aurora`, `Vortex` -- because a member access is what makes the port to the registry provably
// behaviour-neutral. A kind declared after it has nowhere to put a typed struct here, and adding
// one would be exactly the shared-header edit the registry exists to remove, so its numbers live in
// this store instead.
//
// Keyed by `<kind key>/<leaf>`, which is what gives it the same property the three structs have and
// the reason `EffectInstance` is not a variant: an effect that changes kind keeps the settings of
// the kind it left, so switching to a preset and back does not throw work away.
//
// Vectors rather than a map because they are short -- a kind declares tens of rows, not thousands --
// and because a sorted vector serialises in a stable order, which a save that must not churn needs.
struct EffectValueStore {
    std::vector<std::pair<std::string, float>> floats;
    std::vector<std::pair<std::string, glm::vec3>> colors;
    std::vector<std::pair<std::string, std::uint8_t>> flags;
    // A short text a kind names a thing with (a placed volume's grid), which is not a number and not a parameter.
    std::vector<std::pair<std::string, std::string>> texts;

    [[nodiscard]] std::string getText(std::string_view key, const std::string& fallback = {}) const;
    void setText(std::string_view key, std::string value);
    [[nodiscard]] float getFloat(std::string_view key, float fallback) const;
    void setFloat(std::string_view key, float value);
    [[nodiscard]] glm::vec3 getColor(std::string_view key, glm::vec3 fallback) const;
    void setColor(std::string_view key, glm::vec3 value);
    [[nodiscard]] bool getBool(std::string_view key, bool fallback) const;
    void setBool(std::string_view key, bool value);
};

struct EffectInstance; // world/effects/effect_instance.hpp (ADR-702)
enum class EffectStatus : std::uint8_t;



// ---- presets (§10) -----------------------------------------------------------------------------
//
// A style configures the underlying parameters and then gets out of the way; nothing reads `style`
// at runtime. Separate lists per kind because "Rainbow Cosmic" is a comet and "Glowmere
// Bioluminescence" is an aurora, and one list would offer each to the other.

// ADR-500, and these three are the generic form the three per-kind accessors below now adapt:
// every kind's presets and every kind's "Add" button come from its schema, so a new kind gets both
// without a line being written in this file.
[[nodiscard]] std::span<const std::string_view> effectStyleNames(EffectKind kind);
// False when the name is not a style of that kind -- which is what the UI relies on to leave the
// preset combo where it was rather than silently doing nothing to the effect.
bool applyEffectStyle(EffectInstance& effect, EffectKind kind, std::string_view style);
// The ready-made effect the "Add" button makes and the conformance probe uses, for any kind. It
// carries an id derived from `name` (ADR-702) and is owned by the World; attach it elsewhere with
// `insertEffect` after setting `owner`.
[[nodiscard]] EffectInstance makeEffect(EffectKind kind, std::string name);

[[nodiscard]] std::span<const std::string_view> cometStyleNames();
[[nodiscard]] std::span<const std::string_view> auroraStyleNames();
[[nodiscard]] std::span<const std::string_view> vortexStyleNames();
// Applies a style's appearance and shape, leaving name, activation, timing and ground illumination
// alone. False when the name is not a style of that kind.
bool applyCometStyle(EffectInstance& effect, std::string_view style);
bool applyAuroraStyle(EffectInstance& effect, std::string_view style);
// ADR-387. A vortex style leaves `center` alone: where the funnel is in the world is a placement
// decision the scene made, and a preset that moved it would silently unanchor it from the island.
bool applyVortexStyle(EffectInstance& effect, std::string_view style);

// Ready-made effects, so "add a comet" is one call from the UI and one line in a test rather than a
// page of field assignments that can drift from the shipped scene's.
[[nodiscard]] EffectInstance bioluminescentComet(std::string name = "Bioluminescent Comet");
[[nodiscard]] EffectInstance glowmereAurora(std::string name = "Glowmere Aurora");
[[nodiscard]] EffectInstance cosmicVortex(std::string name = "Cosmic Vortex");

// ---- resolution --------------------------------------------------------------------------------


// ---- the geometry every sky kind shares ----------------------------------------------------------
//
// ADR-500. Exported rather than copied into each effect's file. A kind declares its own rows, its
// own presets and its own resolve -- but a second transliteration of the arc is exactly the defect
// ADR-388 records between the CPU and GPU halves of the vortex, and two copies inside one language
// would be that with none of the excuse. The comet and the meteor shower call this function; they
// do not each have one.

// Azimuth is degrees clockwise from +Z, elevation degrees above the horizon. Chosen over "degrees
// from +X counter-clockwise" because a scene's camera is usually written looking down -Z and an
// artist typing 0 should get "straight ahead", not "off to the right".
[[nodiscard]] glm::vec3 directionFromSky(float azimuthDegrees, float elevationDegrees);

// Progress through a crossing, with the acceleration reparameterisation. Monotone for
// `acceleration > -0.5`, which `CometPath::validate` enforces, and fixed at both ends so changing
// the acceleration does not move where the comet starts or finishes.
[[nodiscard]] float reparameterise(float progress, float acceleration);

// A world anchor is a fixed point; a camera anchor is the eye, so the effect keeps its bearing
// however far the camera travels.
[[nodiscard]] glm::vec3 anchorOf(SkyAnchor anchor, const glm::vec3& authored, const glm::vec3& camera);

// The intermediate an effect resolves to, before packing. Exposed because every interesting
// question -- did it activate, where is the head, how far has it flown -- is answerable here with
// no GPU, which is what the tests ask.
struct ResolvedAtmospheric {
    const EffectInstance* effect = nullptr;
    glm::vec3 anchor{0.0f};
    float envelope = 0.0f;     // 0..1: delay, fade in, lifetime and fade out, multiplied together
    double elapsed = 0.0;      // seconds since this pass started, for the phase lanes

    // Comet only. The arc is `dir0 -> dir1` through `omega` radians at `distance` metres, so
    // `pathLength` is a true arc length and speeds and tail lengths in metres mean what they say.
    glm::vec3 dir0{0.0f, 0.0f, 1.0f}; // unit direction from the anchor to the launch point
    glm::vec3 dir1{0.0f, 0.0f, 1.0f}; // ...and to the destination
    float omega = 0.0f;               // radians between them
    float distance = 0.0f;            // metres from the anchor the comet flies at
    float liftAmount = 0.0f;          // midpoint bow towards the zenith, as a fraction of `distance`
    float curveAmount = 0.0f;         // midpoint bow out of the arc's plane, likewise
    glm::vec3 launch{0.0f};           // the crossing's start, in world space (for tests and the ground track)
    glm::vec3 destination{0.0f};
    float pathLength = 0.0f;          // metres of arc
    float travelled = 0.0f;           // metres flown so far, after the acceleration reparameterisation

    // §68: what the subscribed field was doing at this effect's anchor, this frame, and how much of
    // it the effect asked for. Resolved on the CPU once per effect per frame and folded into the
    // numbers the GPU structs already carry -- ADR-055's rule that a transfer function is evaluated
    // once per draw rather than once per fragment, applied to a field instead of to a plant.
    //
    // It is sampled at the ANCHOR rather than at the head, and that is a decision rather than a
    // convenience: the anchor is a pure function of (activation, camera), so the sample is a pure
    // function of time. Sampling at the head would make the comet's own motion an input to the
    // field that drives it, which is a feedback loop an integrator would have to close -- and
    // ADR-091's two-tier determinism has no integrators in it.
    fields::FlowSample flow;
    float flowInfluence = 0.0f; // 0 when unsubscribed, when the name is dead, or when set to 0
};

// §68. What one effect's subscription answers at `anchor` this frame, and how much of it the effect
// asked for. Free functions rather than members because the vortex has no `ResolvedAtmospheric` to
// hang them on -- it is a static field the march samples, not a trajectory -- and because a thing
// that is a pure function of its arguments is a thing a test can ask a question of without building
// a frame.
struct EffectFlow {
    fields::FlowSample sample;
    // 0 when the effect is unsubscribed, when it named a field the bus does not publish, or when
    // the artist set the influence to 0. Those three are deliberately one number downstream: a
    // subscriber's behaviour must not depend on WHY there is no field, only on there being none.
    // Which of the three it was is a question for the report, not for the picture.
    float influence = 0.0f;
    [[nodiscard]] bool active() const { return influence != 0.0f; }
};
[[nodiscard]] EffectFlow resolveEffectFlow(const EffectInstance& effect, const glm::vec3& anchor,
                                           const EffectContext& ctx);

// The three numbers every kind derives from a flow. They are here, shared, rather than open-coded
// in three packers, because "each effect has its own isolated wind handling" is the thing §68 is
// against and three private derivations of one field would be that again one layer down.
//
// `flowAmplitude` is a multiplier on whatever lateral motion the kind already has: 1 in still air,
// more in wind and more again inside a gust front. Unitless, and therefore valid for either
// `FlowUnits` -- which is why the atmospheric family reads `strength` and `gust` rather than `flow`,
// and can subscribe to a wind or a vortex without knowing which it got.
[[nodiscard]] float flowAmplitude(const fields::FlowSample& sample, float influence);
// `flowOffset` is a SPATIAL phase offset in radians, wrapped to [0, tau). Two effects in different
// parts of the sky subscribed to one field get different offsets, which is the property that makes
// this a field rather than a shared clock -- a shared clock would move them in lockstep, and moving
// in lockstep is the tell ADR-055 was written to remove from the meadow.
[[nodiscard]] float flowOffset(const fields::FlowSample& sample, float influence);

// `flowLean` is the DISPLACEMENT DIRECTION and strength a placed medium is pushed in: a vector in
// the XZ plane whose length is the dimensionless amount to lean by, and exactly zero in still air
// or when nothing is subscribed. Multiply it by however many metres a lean of 1 means for your
// kind -- a fraction of a radius for a disc, a fraction of the top radius for a column.
//
// It exists because §68's lean used to be a stage in `buildAtmosphericFrame` and then, briefly, a
// second function pointer in the registry beside `pack` (ADR-580 §68). Neither survived the
// `agent/fog` merge: the flow now reaches the packer (ADR-572 §17) and a kind's wind response is
// the body of its own packer. This is the one derivation those packers share, so that "how much"
// is answered once and only "in what units, for this shape" is per kind.
//
// The speed is clamped to 1 before scaling, so a field that publishes metres per second cannot
// throw a medium across the world -- the cap is what makes this safe against both `FlowUnits`
// without branching on which one it got.
[[nodiscard]] glm::vec3 flowLean(const fields::FlowSample& sample, float influence);

// Mirrors `Comet` in shaders/atmosphere_fx.wgsl. 144 bytes, the same size ADR-207 chose, for the
// same reason: it is what nine vec4s cost and nine is what the lanes need.
struct CometGpu {
    glm::vec4 anchorTravel{0.0f}; // xyz = anchor (world), w = arc length travelled (m)
    glm::vec4 dir0Tail{0.0f};     // xyz = unit direction to the launch point, w = tail length (m)
    glm::vec4 dir1Path{0.0f};     // xyz = unit direction to the destination, w = arc length (m)
    glm::vec4 arc{0.0f};          // x = distance (m), y = omega (rad), z = lift, w = curvature
                                  // (both bows as fractions of the distance)
    glm::vec4 core{0.0f};         // rgb = core radiance (envelope folded in), w = head radius (m)
    glm::vec4 halo{0.0f};         // rgb = halo radiance, w = halo radius (m)
    glm::vec4 tail{0.0f};         // rgb = tail radiance, w = tail falloff exponent
    glm::vec4 shape{0.0f};        // x = tail width (m), y = wisp amount (m), z = wisp scale (1/m),
                                  // w = flow phase
    glm::vec4 sparkle{0.0f};      // x = fragments per metre (0 = off), y = fragment radius (m),
                                  // z = intensity, w = twinkle phase
    glm::vec4 rainbow{0.0f};      // x = cycles per metre, y = phase, z = saturation,
                                  // w = brightness (0 = rainbow off)
};
static_assert(sizeof(CometGpu) == 160);

// Mirrors `Aurora` in shaders/atmosphere_fx.wgsl. The four band vectors are spelled out rather than
// declared as an array because an array inside a struct inside an array is the one uniform layout
// shape that differs between backends often enough to be worth not finding out about.
struct AuroraGpu {
    glm::vec4 config{0.0f};  // x = curtain shells, y = nearest radius (m), z = base height (world Y),
                             // w = curtain height (m)
    glm::vec4 shape{0.0f};   // x = wave amplitude, y = wave scale, z = turbulence, w = complexity
    glm::vec4 flow{0.0f};    // x = flow phase, y = drift phase, z = vertical phase, w = layer spacing
    glm::vec4 low{0.0f};     // rgb = base radiance (intensity and envelope folded in), w = opacity
    glm::vec4 mid{0.0f};     // rgb = mid radiance, w = bloom weight
    glm::vec4 top{0.0f};     // rgb = top radiance, w = edge brightness
    glm::vec4 detail{0.0f};  // x = filaments, y = sparkle, z = spectrum shape amount, w = horizon glow
    glm::vec4 audio{0.0f};   // x = bass, y = lowMid, z = mid, w = high -- depths, already sensitised
    glm::vec4 audio2{0.0f};  // x = beat depth, y = rainbow amount, z = rainbow scale, w = rainbow phase
    glm::vec4 anchor{0.0f};  // xyz = shell centre (world), w = rainbow saturation
    glm::vec4 band0{0.0f};   // the spectrum, low to high: bins 0..3
    glm::vec4 band1{0.0f};   // bins 4..7
    glm::vec4 band2{0.0f};   // bins 8..11
    glm::vec4 band3{0.0f};   // bins 12..15
    // ADR-939: x = the glints' high-band depth, already sensitised (`AuroraAudio::glints` x
    // `sensitivity`); yzw = 0. Last, so no lane above moved. The bins above arrive sensitised too:
    // each one's distance from the neutral 0.5 is scaled by the sensitivity.
    glm::vec4 audio3{0.0f};
    // ADR-1641: x = 1 for ribbons (0 = the curtains), y = altitude above the anchor (m), z = planes, w = fold size (m)
    glm::vec4 ribbon0{0.0f};
    // ADR-1641: x = sheet width (fraction of a fold), y = swirl, z = lower-rim variation (curtain heights),
    // w = fade distance (m)
    glm::vec4 ribbon1{0.0f};
    // ADR-1652: x = the travelling pulse, 0..1 (0 = none, every lane 0), y = its brightness gain, z = how much it
    // widens the sheets, w = the front's width (curtain heights)
    glm::vec4 ribbon2{0.0f};
};
static_assert(sizeof(AuroraGpu) == 288);

// ADR-1651: the live ladder's lever on the ribbons' plane march. `scale` < 1 takes that fraction of the packed plane
// count (rounded, at least 8, the march's own floor); 1 (or more) leaves the slot exactly as packed, and a slot that is
// not ribbons (`ribbon0.x` 0, the curtains) is never touched.
void applyAuroraStepScale(AuroraGpu& g, float scale);

// The ground illumination every live effect contributes, summed. One block rather than one per
// effect because §6 asks for *cinematic* light rather than correct light, and a sum of coloured
// washes is what that is -- while a per-effect list would put a loop in the surface shader for a
// term that is a single add.
struct SkyGroundGpu {
    glm::vec4 ambient{0.0f}; // rgb = hemispheric radiance from the auroras, w = 0
    glm::vec4 point{0.0f};   // xyz = the brightest comet's ground track point, w = radius (m)
    glm::vec4 pointColor{0.0f}; // rgb = its radiance, w = falloff exponent
};
static_assert(sizeof(SkyGroundGpu) == 48);

// ---- the placed volumetric media (ADR-562) ------------------------------------------------------

// How many placed media the march carries. Four to start, and the number is a MARCH-COST decision
// rather than a capacity one: a slot is 288 bytes, so eight would be 2 KB against a 64 KB uniform
// limit. ADR-374 measured one medium at +5.5 ms of a 13.5 ms frame and ADR-560 measured a fog bank
// at 7.14 ms of `volume.march`, with the cost tracking how many (pixel, step) samples have non-zero
// density -- which is what the per-slot ray interval is for, and what has to be measured before
// this rises.
inline constexpr std::size_t kMaxMedia = 4;

// 16 `vec4` per medium. The vortex uses 12 (nine field + three colour) plus `spill` in the 13th;
// the tornado uses 13 and was 14 by the end of its Phase 2. Sized 16 so a medium gaining a term is
// not a shared-header edit -- the headroom is 64 bytes a slot and it buys the same property the
// packed form buys, which is that adding a kind changes nothing here.
inline constexpr std::size_t kMediumLanes = 16;

// One placed medium, as the march will read it.
//
// `kind` selects the density function; the lanes are that kind's packed parameters and their
// meaning is documented beside each kind's `pack`. Padding is EXPLICIT so the struct has none of
// its own and a whole-struct `memcmp` is total -- see `effect_conformance.cpp`'s preamble for the
// bug that makes this worth stating.
struct MediumSlot {
    glm::vec4 lane[kMediumLanes]{};
    std::uint32_t kind = 0; // EffectKind, compared as a scalar
    std::uint32_t pad[3]{};
};

// The names a placed volume (ADR-3176) refers to its grids by, carried beside its slot. Fixed-size and zero-padded, so
// the frame stays an aggregate with no allocation and a whole-array compare is total. All zero for every other kind.
struct MediumSource {
    char grid[40]{};        // the density grid's field name; empty is none
    char temperature[40]{}; // the temperature grid's field name; empty is none
};

// ADR-563: the fog bank's field, evaluated on the CPU from the same packed lanes the march reads.
// The transliteration of `shaders/fog.wgsl` -- see `world/fog_field.cpp` for why it takes a slot
// rather than a struct of its own.
// ADR-718: `step` is the march's step at `p` (direction times spacing), which the turbulence
// band-limits itself against; the zero default is a point sample, the unfiltered field.
[[nodiscard]] float fogShapeAt(const MediumSlot& m, const glm::vec3& p, float t = 0.0f,
                               const glm::vec3& step = glm::vec3(0.0f));
[[nodiscard]] float fogMacroDetail(const MediumSlot& m, const glm::vec3& p, float t);
[[nodiscard]] float fogEllipticalRadius(const MediumSlot& m, const glm::vec3& rel);
[[nodiscard]] float fogVerticalProfile(const MediumSlot& m, float relY);
// ADR-571 (§24): the density response curve. Identity at threshold 0, softness 0, contrast 1.
[[nodiscard]] float fogDensityRemap(const MediumSlot& m, float shape);
// ADR-575 (§26): how much the bank's GLOW follows its height profile. 1 at amount 0.
[[nodiscard]] float fogEmissionHeight(const MediumSlot& m, float relY);

// ADR-566, the brief's §9: which local volume primitive a bank is. The order is the order of the
// names `volumetric_fog_effect.cpp` offers and of the constants in `shaders/fog.wgsl`, and the
// three lists agreeing is what `test_fog_primitives.cpp` checks rather than assumes.
//
// APPEND ONLY. The index is what `values` and a project parameter carry; the NAME is what a scene
// file carries (ADR-566's reason for `FieldType::Choice` serialising as a string), so inserting
// in the middle would change what every saved bank is.
enum class FogShape : int { Bank = 0, Sphere, Ellipsoid, Box, Capsule, Cylinder };
inline constexpr int kFogShapeCount = 6;

[[nodiscard]] FogShape fogShapeKindOf(const MediumSlot& m);
// 1 at the primitive's surface, less inside, and the field is zero past 1.35 for every shape.
[[nodiscard]] float fogPrimitiveDistance(const MediumSlot& m, const glm::vec3& rel);

// ADR-713 (§16): the flow controls. Each is a pure function of the transport second and the lanes,
// and the identity at its default. `kFogTurbulenceGain` must equal the constant of the same name in
// `shaders/fog.wgsl`; the parity test would see a disagreement as a displacement mismatch.
inline constexpr float kFogTurbulenceGain = 1.3f;
[[nodiscard]] glm::vec3 fogStructureFrame(const MediumSlot& m, const glm::vec3& p, float t); // swirl
[[nodiscard]] float fogSwell(const MediumSlot& m, float t);
[[nodiscard]] glm::vec3 fogSwellOffset(const MediumSlot& m, const glm::vec3& rel, float swell);
[[nodiscard]] glm::vec3 fogSemiAxes(const MediumSlot& m);
[[nodiscard]] glm::vec3 fogTurbulence(const MediumSlot& m, const glm::vec3& p, float t,
                                      const glm::vec3& step = glm::vec3(0.0f));
// ADR-718: the flow's own coordinates at `p` (rest frame, yawed, in semi-axes), and the two octave
// weights a march step of `step` can carry (independent of position: the map is affine): 1 up to half a cycle per step, 0 from one cycle per
// step. (1, 1) for a zero step. `kFogBandFull`/`kFogBandZero` must equal the WGSL constants.
inline constexpr float kFogBandFull = 0.5f;
inline constexpr float kFogBandZero = 1.0f;
[[nodiscard]] glm::vec3 fogFlowLocal(const MediumSlot& m, const glm::vec3& p, float t);
[[nodiscard]] glm::vec2 fogTurbulenceBand(const MediumSlot& m, float t, const glm::vec3& step);
// How many cycles of the flow's first octave `step` crosses.
[[nodiscard]] float fogFlowCycles(const MediumSlot& m, float t, const glm::vec3& step);
[[nodiscard]] float fogTurbulenceReach(const MediumSlot& m);
// The field at the (possibly displaced) point `q` with primitive-frame offset `rel`: the pre-ADR-713
// body of `fogShapeAt`, which calls it on both of its paths.
[[nodiscard]] float fogShapeFrom(const MediumSlot& m, const glm::vec3& q, const glm::vec3& rel, float t);
// The analytic part of that: the rim times the vertical profile, before the detail and the curve.
[[nodiscard]] float fogShapeBase(const MediumSlot& m, const glm::vec3& rel);

// ADR-3366: a march step read as a cell: the fog's shape and detail several times inside the step, with
// its flow read once, in the middle, and sloped as it changed since the last step. The constants must equal
// the WGSL ones.
inline constexpr float kFogCellFeature = 0.5f;
inline constexpr float kFogCellPlain = 1.0f;
inline constexpr float kFogCellDetail = 0.5f;
inline constexpr std::uint32_t kFogCellMax = 16;
inline constexpr float kFogCellFaint = 0.006f;
inline constexpr float kFogCellFull = 0.5f;
inline constexpr int kFogSparseSteps = 10; // under this, twice the steps through a fog with a flow
struct FogCell {
    float shape = 0.0f;  // the field's mean over the span
    glm::vec2 keys{0.0f}; // `fogColourKeys` averaged over the fog in the span, weighted by its density
    float at = 0.5f;     // where in the span the fog is, 0..1: its centre of density
};
// How far a density is from the deep colour to the middle one (x), and into the accent (y).
[[nodiscard]] glm::vec2 fogColourKeys(float shape);
// How many samples the fog needs over `span`: a vector along the ray plus how much more the flow moves
// its far end than its near one. 1 means the march's own sample resolves it. A span the fog is faint in
// (`densest`, from `fogCellDensest`) needs fewer.
[[nodiscard]] std::uint32_t fogCellSamples(const MediumSlot& m, const glm::vec3& span, float densest = 1.0f);
// The analytic shape below which the fog is under `kFogCellFaint` whatever its detail; 0 for a fog with
// neither flow nor detail, where leaving a sample out saves nothing.
[[nodiscard]] float fogLeastShape(const MediumSlot& m);
// The most the fog can be anywhere in [p0, p0 + span], wherever the flow takes it; 0 under `kFogCellFaint`.
[[nodiscard]] float fogCellDensest(const MediumSlot& m, const glm::vec3& p0, const glm::vec3& span, float t);
// The fog over [p0, p0 + span] in `n` samples offset by `jitter`; `d0` and `d1` are how far the
// flow moves the two ends.
[[nodiscard]] FogCell fogCellAt(const MediumSlot& m, const glm::vec3& p0, const glm::vec3& span, const glm::vec3& d0,
                                const glm::vec3& d1, std::uint32_t n, float jitter, float t);

// ADR-714 (§25): height and distance colour. Luminance-preserving by construction: the tint moves
// hue and saturation and leaves the luminance the density hierarchy set exactly where it was.
[[nodiscard]] float fogLuminance(const glm::vec3& c);
[[nodiscard]] glm::vec3 fogHueMix(const glm::vec3& base, const glm::vec3& tint, float w);
[[nodiscard]] float fogHeightColourWeight(const MediumSlot& m, float relY);
[[nodiscard]] float fogDistanceColourWeight(const MediumSlot& m, float cameraDistance);
[[nodiscard]] glm::vec3 fogTintedColour(const MediumSlot& m, const glm::vec3& base, float relY,
                                        float cameraDistance);

// ADR-566: the claim `shaders/volume.wgsl` clips a ray to -- a vertical cylinder that must contain
// every non-zero sample of this slot's field. `radiusXZ < 0` means the slot is off. See
// `world/medium_bound.cpp` for why a bound is allowed to be generous and never allowed to be
// tight, and `test_medium_bound.cpp` for the containment property itself.
struct MediumBound {
    float radiusXZ = -1.0f; // about the slot's centre, in metres
    float yBot = 1.0f;
    float yTop = -1.0f;
    // ADR-710: a wider CAP on top of the cylinder, for a medium that is broad only near its top (a
    // tornado's wall cloud). The claim is the union: {r <= radiusXZ, yBot <= y <= yTop} and
    // {r <= capRadiusXZ, capYBot <= y <= yTop}. A kind with no cap has `capRadiusXZ == radiusXZ` and
    // `capYBot == yBot`, which makes the union the one cylinder it always was.
    float capRadiusXZ = -1.0f;
    float capYBot = 1.0f;
};
[[nodiscard]] MediumBound mediumBound(const MediumSlot& m);

// ADR-572 (the fog brief's §17): what the air is doing where this medium is, as a packer needs it.
//
// The flow reaches `pack` at all because §17 asks a medium to respond to a flow field and the
// packer is where a medium's motion is computed. It is a STRUCT rather than two parameters so a
// second thing the air knows can be added without touching every kind again -- which is the cost
// this ADR paid once and would rather not pay twice.
//
// `influence` is 0 whenever the effect is unsubscribed, names a dead field, or set its own
// subscription to 0, so a packer that multiplies by it needs no branch. The default-constructed
// value is exactly that state, which is what lets a test pack a medium without inventing a flow.
struct MediumFlowInput {
    fields::FlowSample sample{};
    float influence = 0.0f;
};

// ADR-566: pack one effect into the bytes the march reads -- its kind's packer, the reserved-lane
// check and the kind tag, in the one order that is correct. `buildAtmosphericFrame` calls it for
// every seated medium; a test calls it to get exactly those bytes rather than a second copy of
// the sequence (ADR-554).
void packMediumSlot(const EffectInstance& e, float envelope, MediumSlot& slot,
                    const MediumFlowInput& flow = {});

// What one frame hands the renderer. A plain aggregate so nothing allocates and `scene::Scene` can
// hold it by value beside `waves`.
struct AtmosphericFrame {
    std::uint32_t cometCount = 0;
    std::uint32_t auroraCount = 0;
    // ADR-562: the placed volumetric media, as PACKED LANES rather than authored structs.
    //
    // This was `bool hasVortex; Vortex vortex;` -- one slot, and the second placed medium in a
    // scene rendered as nothing at all. ADR-560 measured that: a fog bank and a cosmic vortex
    // authored together produced a frame byte-identical to whichever appeared FIRST in the array,
    // with the loser contributing not one pixel and nothing anywhere saying so.
    //
    // Why lanes and not `{ kind; Vortex; Tornado; }`. The frame already carries `CometGpu` and
    // `AuroraGpu` -- packed GPU structs -- so a slot holding an authored struct was the exception,
    // not the pattern, and generalising the exception costs a member in a shared header per medium
    // kind, which is the edit ADR-500 exists to delete (§35 names smoke, clouds, dust and steam).
    // Lanes are a fixed 16 `vec4` whatever kinds exist.
    //
    // It also removes a class of bug this file has already had: `frameDiffers`'s first version
    // compared the PADDING between `hasVortex` and `vortex` and reported a difference that was not
    // one. An array of `vec4` has no interior padding, so the comparison is one `memcmp` that
    // cannot be wrong.
    //
    // ADR-390 refused to pack in the world because `packCosmicOcean` took a `CosmicQualityScale`
    // and the tier is the renderer's to know. Checked rather than inherited: **neither
    // `packVortex` nor `packTornado` takes a tier**, so that reason is absent here. A medium that
    // needs one at pack time is this decision's revisit trigger.
    std::uint32_t mediumCount = 0;
    MediumSlot media[kMaxMedia]{};
    // ADR-3176: what each slot's grids are called, for the kinds that name any (the placed volume).
    MediumSource mediaSource[kMaxMedia]{};
    // ADR-560's headline defect, wired to somewhere a person can see it. The resolve has always
    // counted what it dropped; `AtmosphericCounts::dropped` had exactly one reader in the tree and
    // it was a CPU conformance finding, so in a running editor the number did not exist. Two
    // comments claimed the limit was "reported -- a stated limit, not a silent no-op". It was not.
    //
    // `agent/tornado` produced the strongest statement of what that costs: a seven-variant showcase
    // that renders a FLAT GREY FRAME. Seven media authored, one slot, the survivor chosen by array
    // order, and the winner a 70 m dust devil sub-pixel at group distance -- an entirely blank
    // deliverable with no warning anywhere in the log. This is the difference between an empty
    // render being explicable and being a mystery.
    std::uint32_t mediaDropped = 0;
    // Samples the shader marches down each comet's tail. A quality control (§12): lowering it
    // costs smoothness and not brightness, because the accumulation is normalised by the count and
    // the sample width has a floor of the sample spacing.
    std::uint32_t cometSteps = 24;
    CometGpu comets[kMaxGpuComets]{};
    AuroraGpu auroras[kMaxGpuAuroras]{};
    SkyGroundGpu ground{};

    // True when anything drawn BY THE ATMOSPHERIC SKY LAYER -- `shaders/atmosphere.wgsl` plus
    // `atmosphere_fx.wgsl` -- is live. The renderer skips that whole fullscreen draw on false, so a
    // scene with no comet and no aurora pays for none of it, not even a uniform branch.
    //
    // ONE kind of this family is deliberately absent, and the asymmetry is the point rather than
    // an oversight: the vortex is rasterised by the volumetric march and contributes not a single
    // term to `atmosphereSkyAt`, so switching this predicate on for it would run a fullscreen draw
    // that evaluates two empty loops and adds exactly zero to every sky pixel. That is a cost, not
    // a fix.
    //
    // There were TWO such kinds until the Cosmic Ocean was removed (ADR-441). It had gone further
    // still -- its own pipeline and its own `Draw(3)` -- and it is worth recording why that mattered
    // here: ADR-390 §8 instructed `|| hasCosmicOcean` on this line, written against a design in
    // which the ocean was one more term inside `atmosphereSkyAt`, and the implementation that
    // shipped took a separate pipeline instead. An instruction inherited from a superseded design
    // would have cost a fullscreen draw for nothing.
    //
    // Add a kind here only if it is drawn by shaders/atmosphere.wgsl.
    [[nodiscard]] bool any() const { return cometCount > 0 || auroraCount > 0; }
};

// Resolves every enabled effect. Returns how many of each were written; effects past the caps are
// dropped (the caller warns). An effect whose activation is closed resolves with `envelope == 0`
// and is **not** written, so a scene full of dormant comets costs the GPU nothing.
struct AtmosphericCounts {
    std::size_t comets = 0;
    std::size_t auroras = 0;
    std::size_t vortices = 0; // ADR-387; at most one is used, the rest count as dropped
    std::size_t dropped = 0;

    // The one live vortex, as the arm that claimed it saw it -- effect pointer and lifecycle
    // envelope.
    //
    // These exist because `buildAtmosphericFrame` used to find the vortex again with a second loop
    // of its own, over `effects`, testing only `enabled && vortex.active()`. That loop ignored the
    // activation window and the timing envelope entirely, while the comment above it said they
    // "were already applied by the resolve above" -- ADR-385's shape exactly, a stated reason that
    // stopped anyone checking. One resolve, one answer.
    ResolvedAtmospheric vortex{};
};
// §68 added `vortices`. A vortex has no trajectory, so before this it resolved into a count and
// nothing else, and `buildAtmosphericFrame` found its payload by walking `effects` a second time.
// That was fine while the payload was the authored struct copied through, and stopped being fine
// the moment the resolve had something to SAY about a vortex -- what the field it subscribes to is
// doing where it stands. Writing it into a record the caller already holds is how the other two
// kinds work, and a second walk that re-derives what the first walk knew is how the two drift.
//
// Defaulted, so every caller written before this compiles and behaves exactly as it did: an empty
// span means the vortex is counted and not recorded, which is what used to happen.
AtmosphericCounts resolveAtmosphericEffects(std::span<const EffectInstance> effects,
                                            const EffectContext& context,
                                            std::span<ResolvedAtmospheric> comets,
                                            std::span<ResolvedAtmospheric> auroras,
                                            std::span<ResolvedAtmospheric> vortices = {},
                                            std::span<const std::uint32_t> order = {},
                                            std::span<EffectStatus> status = {});

// Packing, pure so a test can read every lane.
[[nodiscard]] CometGpu packComet(const ResolvedAtmospheric& resolved);
[[nodiscard]] AuroraGpu packAurora(const ResolvedAtmospheric& resolved, std::span<const float> spectrum);

// Every step, into the frame block the renderer reads.
//
// ADR-702: `effects` is the scene's ONE list, so instances of the surface-wave types are skipped here
// (`resolveWaves` owns them). `order` and `status` are as `resolveWaves` documents them: the walk
// order, and a per-instance report the Effects panel reads -- the reader `dropped` never had.
void buildAtmosphericFrame(std::span<const EffectInstance> effects, const EffectContext& context,
                           AtmosphericFrame& out, std::span<const std::uint32_t> order = {},
                           std::span<EffectStatus> status = {});

// Where a comet is at this instant, in world space. The shader computes the same curve from the
// packed lanes; this is the CPU half, used for the ground track and by the tests that check a
// trajectory is a pure function of its parameters and the transport second.
[[nodiscard]] glm::vec3 cometPositionAt(const ResolvedAtmospheric& resolved, float arcLength);

} // namespace avgen::world
