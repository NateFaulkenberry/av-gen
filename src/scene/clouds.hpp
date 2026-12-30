#pragma once

// ADR-1289: sculptural clouds from authored lobes -- the third Environment (ADR-1200 seam).
//
// A cloud mass is a list of soft ellipsoid lobes (centre, radius, per-axis scale, density, edge softness), authored in
// Blender against the shot's composition and exported as JSON (`*.lobes.json`, 03-hero-assets.md). The renderer
// (rendering::CloudRenderer) ray-marches the union of the lobes, eroded by noise, against the frame's linear depth, and
// shades it with a directional key (the moon), a two-colour ambient (sky above, ground below) and a warm horizon light
// that only reaches the lower, horizon-facing parts. It composites over the lit frame before the medium, so the
// distance haze and the bloom treat it like any other pixel.
//
// ADR-2100 (Cloud Environment v2) extends the block without a second renderer:
//   * an unbounded analytic cloud SEA (`sea`): a height band whose density is a coverage map times a 3D shape noise, so
//     an ocean of cloud runs to the horizon with no edge and opens into breaks where the coverage is low;
//   * GLOW emitters (`glows`): coloured light sources (a settlement's neon) that light the cloud from inside and below,
//     occluded by the cloud between;
//   * motion and routing: a drift (wind, metres per second), a swell, and registered parameters
//     (`clouds/<leaf>`, `clouds/glow/<i>/...`) so palette moods and audio reach the clouds through ordinary routes;
//   * a cheaper march: reduced resolution with jittered steps, temporal accumulation and a depth-aware upsample, lobes
//     binned on a grid so a sample reads only the lobes near it, and steps that grow with distance.

#include "core/error.hpp"

#include <glm/glm.hpp>
#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace avgen::params {
class IParameter;
class ParameterSet;
} // namespace avgen::params

namespace avgen::scene {

struct CloudLobe {
    glm::vec3 centre{0.0f};
    float radius = 100.0f;
    glm::vec3 scale{1.0f};
    float density = 1.0f; // 0..1
    float soft = 0.35f;   // edge softness, a fraction of the radius
    float erode = 1.0f;   // ADR-2107: this lobe's share of the block's `erosion` (0 = kept whole: a wall that must hide)
    std::string bob;      // ADR-2112: the bobbing formation this lobe rides ("" = none); resolved to `bobIndex`
    int bobIndex = -1;
};

// ADR-2112: a bobbing formation -- a group of lobes (and the glows, beams and scene nodes that name it) that rises and
// sinks as one, as if floating on a swell. y moves by amplitude.y over `period` seconds; x and z drift by amplitude.x/z
// over 1.618 and 1.83 periods (never a closed orbit). `lift` (metres, clamped to +-liftMax) is added to y: the route
// target (`clouds/bob/<i>/lift`). The offset is a pure function of the timeline second and the lift, so a seek lands
// where play would.
struct CloudBob {
    std::string name;
    glm::vec3 amplitude{0.0f, 2.0f, 0.0f}; // metres
    float period = 8.0f;                   // seconds of the vertical bob
    float phase = 0.0f;                    // 0..1 of a period
    float liftMax = 0.0f;                  // metres the routed lift may reach either way (the bins' margin)
    float lift = 0.0f;                     // metres (a live value; 0 at rest)
};
inline constexpr std::size_t kMaxCloudBobs = 32;
[[nodiscard]] glm::vec3 cloudBobOffset(const CloudBob& bob, double seconds);
// the largest offset a formation can reach on each axis (the bins and the box grow by it)
[[nodiscard]] glm::vec3 cloudBobReach(const CloudBob& bob);

// ADR-2113: the wisp layer -- thin, tattered, drifting cloud-fog low over the sea (and round authored zones, e.g. a
// floating island's rim), marched and lit with the rest of the cloud. Density is warped Worley noise squashed into
// sheets, thresholded by `coverage` and torn by a finer octave (`tatter`). Walking figures part and swirl it: `wakes`
// names scene nodes (a trailing '*' matches a prefix); each frame the composition writes up to 16 of them (nearest the
// camera) into `wakePoints` with their velocity.
// A wisp region: a soft-edged ellipse in plan (fading over its outer 30 %) at a floor height; the layer peaks 1 m
// under the floor and thins to nothing `above` metres over it and `below` metres under it.
struct CloudWispZone {
    std::string name;
    glm::vec2 centre{0.0f};   // x, z
    float floor = 0.0f;       // metres (y)
    glm::vec2 radii{50.0f};   // metres along the ellipse's own x and z
    float yaw = 0.0f;         // radians about +y
    float below = 6.0f;       // metres
    float above = 1.5f;       // metres
    float density = 1.0f;     // 0..1, times the layer's density
    std::string bob;          // a formation to ride ("" = none)
    int bobIndex = -1;
};
struct CloudWisps {
    bool enabled = false;
    float base = 0.0f;         // metres: the band's floor; no band unless top > base (zones only)
    float top = 0.0f;          // metres: its ceiling
    float density = 0.3f;      // a multiplier (thin: 0.1-0.6)
    float scale = 60.0f;       // metres: the wavelength of the main sheets
    float coverage = 0.45f;    // 0..1: the fraction of the band that holds wisps
    float tatter = 0.6f;       // 0..1: how much the fine octave tears the edges
    float stretch = 2.5f;      // >= 1: horizontal sheets (vertical frequency x this)
    glm::vec3 drift{1.5f, 0.0f, 0.6f}; // m/s of its own wind
    float wakeRadius = 1.2f;   // metres round a figure that it parts
    float wakeStrength = 0.8f; // 0..1: how much it clears there
    float wakeSwirl = 1.5f;    // radians of twist at a figure
    float wakeHeight = 3.0f;   // metres above a figure's feet that it reaches
    float wakeTrail = 2.5f;    // seconds of a walker's path behind it that stays parted (refilling along it)
    std::vector<std::string> wakes;          // node names (or prefixes ending in '*')
    std::vector<CloudWispZone> zones;        // at most 16
    std::vector<glm::vec4> wakePoints;       // runtime: (position, 0) per wake, written by the composition
    std::vector<glm::vec4> wakeVelocities;   // runtime: (velocity m/s, 0)
    // ADR-2119: mist sheets -- extra horizontal fog banks at their own heights, scales and winds (low banks blending
    // a town's cloud into the sea, a sheet round the stilts, a high thin veil), each a disc in plan (radius 0 = the
    // whole sky) whose density fades over its outer 30 % and over the bottom 30 % and top 55 % of its height band.
    struct Layer {
        std::string name;
        glm::vec2 centre{0.0f};      // x, z
        float radius = 0.0f;         // metres; 0 = unbounded
        float base = 0.0f;           // metres (y)
        float top = 10.0f;           // metres (y)
        float density = 0.5f;        // times the layer's own noise, against the block's extinction
        float scale = 40.0f;         // metres: the sheets' wavelength
        float coverage = 0.5f;       // 0..1
        float stretch = 3.0f;        // >= 1: horizontal sheets
        glm::vec3 drift{1.0f, 0.0f, 0.4f}; // m/s
    };
    std::vector<Layer> layers;               // at most kMaxCloudWispLayers
};
inline constexpr std::size_t kMaxCloudWispZones = 24;
inline constexpr std::size_t kMaxCloudWakes = 16;
inline constexpr std::size_t kMaxCloudWispLayers = 6;

// ADR-2119: churn -- the cloud's noise evolves in place instead of only sliding with the wind. Every erosion, billow
// and wisp tap is read twice, advected along a slow boil (rising, turned by the curl field) by two clocks half a
// `period` apart and cross-faded so each restarts unseen at zero weight; each restart reads a fresh region of the
// volume. The curl field that tatters the billows drifts too (`writhe`). A pure function of the timeline second.
struct CloudChurn {
    float amount = 0.0f;     // 0..1: 0 = off (the ADR-2106 noise, unchanged)
    float period = 8.0f;     // seconds of one advection clock
    float boil = 1.5f;       // m/s the billows rise and roll along the curl field
    float writhe = 0.6f;     // m/s the curl field's sample point moves (tatters that writhe)
};

// ADR-2120: a vortex in the cloud sea -- a whirlpool round a vertical axis. Inside `radius` the relief sea's surface
// descends in a funnel of `shelves` helical terraces (one turn of the helix falls `pitch` shelves) to an open eye of
// `eye` metres, where the sea is gone; the surface's noise and the billows swirl round the axis at an angular speed
// that falls with the radius (spin / (1 + (r / core)^2), core = 1.5 eye), twisting with depth (`twist` rad per 100 m),
// advected on the churn's two clocks so the winding stays bounded. `glow` lights the funnel from the eye below
// (falling with height over `glowHeight` and with the distance from the eye). `pulse` (a route target) breathes the
// funnel's depth and the eye. An optional column of mist spirals up out of the eye. Plan coordinates are the ellipse's (x / elongation after the yaw), as the breaks'.
struct CloudVortex {
    bool enabled = false;
    glm::vec2 centre{0.0f};      // x, z
    float radius = 600.0f;       // metres: the swirl's reach (along the narrow axis)
    float eye = 160.0f;          // metres: the open eye
    float elongation = 1.0f;
    float yaw = 0.0f;            // radians
    float depth = 200.0f;        // metres the funnel falls from the sea's surface to the eye's rim
    float spin = 0.08f;          // rad/s at the eye
    float twist = 0.6f;          // radians per 100 m of depth
    float wind = 2.5f;           // radians the noise is wound round the axis from the rim to the eye (log-spiral
                                 // streaks a still frame reads as a whirl)
    int shelves = 5;             // 0..12 terraces
    float pitch = 1.0f;          // how far (in shelves) the ledges wind in and out with the arms
    int arms = 3;                // 0..8 spiral arms in the sea round the funnel
    float armDepth = 0.35f;      // 0..1: how deep the arms' troughs cut (times the relief)
    glm::vec3 glowColor{0.4f, 0.3f, 1.0f};
    float glow = 0.0f;           // intensity (a route target)
    float glowHeight = 120.0f;   // metres
    float pulse = 0.0f;          // -1..1 (a route target): + deepens the funnel and widens the eye
    // the column: a sheath of mist spiralling up out of the eye (widening as it rises), `arms` bands climbing round
    // the axis one turn every `columnPitch` metres, lit by the glow from below. 0 = none.
    float column = 0.0f;         // metres above the sea's mean top it reaches
    float columnDensity = 0.6f;
    float columnPitch = 160.0f;  // metres of rise per turn of a band
};

// ADR-2100: the analytic sea of cloud. Unbounded in x and z; between `base` and `top` in y.
struct CloudSea {
    bool enabled = false;
    float base = -300.0f;          // metres: the band's floor
    float top = 0.0f;              // metres: the band's ceiling (the swell raises it)
    float coverage = 0.6f;         // 0..1: the fraction of the sea that is cloud (low = breaks open)
    float coverageScale = 0.0003f; // cycles per metre of the coverage map (the size of the breaks)
    float density = 1.0f;          // 0..4: a multiplier on the sea's density
    // ADR-2101: a sea with relief. relief > 0 switches the band model for a TOP SURFACE: a height field (one swell of
    // `reliefScale` metres plus three octaves of billow noise, rounded tops and creased troughs) of +-`relief` metres
    // about `top`, bumped in 3D by `billow` metres of the shape noise (cauliflower), with the cloud solid below it down
    // to `base`. The key's light is then shadowed by the height field itself (crests lit, troughs dark).
    float relief = 0.0f;           // metres; 0 = the ADR-2100 band
    float reliefScale = 2000.0f;   // metres: the wavelength of the largest swell
    float billow = 0.0f;           // metres of 3D bumps on the surface
    float farFade = 0.0f;          // 0..1: the share of maxDistance over which the far sea fades out (0 = none)
    struct Break {
        glm::vec2 centre{0.0f};    // x, z
        float radius = 200.0f;     // metres, across the narrow axis
        float elongation = 1.0f;   // the long axis is radius * elongation, along x before the yaw
        float yaw = 0.0f;          // radians about +y
    };
    std::vector<Break> breaks;     // at most 2: holes through the sea, all the way down
};

// ADR-2100: a glow emitter: light from inside or below the cloud (a city's neon), falling off over `radius`.
struct CloudGlow {
    std::string name;              // optional; the parameters are keyed on the index
    glm::vec3 position{0.0f};
    glm::vec3 color{1.0f, 0.3f, 0.8f};
    float radius = 300.0f;         // metres at which the light has fallen to half; it is gone by 4x
    float intensity = 1.0f;
    float shadow = 1.0f;           // ADR-2107: this glow's share of the block's `glowShadow` (0 = a glow deep in cloud
                                   // that must still light the cloud round it)
    std::string bob;               // ADR-2112: a formation to ride ("" = none)
    int bobIndex = -1;
};

inline constexpr std::size_t kMaxCloudGlows = 32; // ADR-2104: 16 -> 24 (the Veil's inner pockets); ADR-2107: 32

// ADR-2102: a turning searchlight (a lighthouse) marched with the cloud: soft cones of light that scatter in the clear
// air (cut by the opaque scene, hidden behind cloud) and light the cloud they pass through. `count` arms are spread
// evenly in yaw (2 = two opposed beams) and turn together about +y at `rpm`; the angle is a pure function of the
// timeline second, so a seek lands where play would.
struct CloudBeam {
    std::string name;              // optional; the parameters are keyed on the index
    glm::vec3 origin{0.0f};        // the lamp
    int count = 1;                 // arms (1..8 in all beams together)
    float yaw = 0.0f;              // degrees at t = 0: 0 = +x, 90 = -z (counter-clockwise seen from above)
    float elevation = 0.0f;        // degrees above the horizontal
    float rpm = 0.0f;              // turns per minute (negative = clockwise seen from above)
    float length = 1000.0f;        // metres the light reaches
    float halfAngle = 1.5f;        // degrees: the cone's half-width (where the light has fallen to e^-2)
    float radius = 1.0f;           // metres: the half-width at the lamp
    glm::vec3 color{1.0f};
    float intensity = 1.0f;
    std::string bob;               // ADR-2112: a formation to ride ("" = none)
    int bobIndex = -1;
};
inline constexpr std::size_t kMaxCloudBeamArms = 24; // ADR-2121: 8 -> 24 (a stage's spots beside the lighthouses)

// ADR-2102: a glow in the sky around a bright body (the moon's corona), behind the cloud and the opaque scene.
struct CloudHalo {
    bool enabled = false;
    glm::vec3 direction{0.0f, 0.2f, 1.0f}; // toward the body (normalised on load)
    glm::vec3 color{0.3f, 0.3f, 0.4f};
    float radius = 6.0f;           // degrees: the inner glow's e-folding angle (an outer glow four times wider)
    float intensity = 1.0f;
};

struct Clouds {
    bool enabled = true;
    std::string source;               // the lobes file as authored (relative to the scene file), or empty when inline
    std::vector<std::string> masses;  // which masses of the file to use; empty = all
    std::vector<CloudLobe> lobes;     // resolved
    // ADR-2104: a second lobe set binned on its own coarser grid (far formations kilometres out). In one set they
    // stretch the grid's cells to hundreds of metres and overflow the hero cells; apart, each grid keeps its own scale.
    // Inline only ("farLobes": an array). Its lobes count against kMaxCloudLobes together with `lobes`.
    std::vector<CloudLobe> farLobes;
    float extinction = 0.006f;        // per metre at density 1
    int steps = 96;                   // view march steps (8..512)
    int lightSteps = 6;               // steps toward the key (0..32)
    float lightDistance = 400.0f;     // metres the shadow march reaches
    glm::vec3 lightDirection{0.0f, 0.3f, 1.0f}; // toward the key (normalised on load)
    glm::vec3 lightColor{0.55f, 0.65f, 1.0f};
    float lightIntensity = 1.0f;
    float anisotropy = 0.55f;         // Henyey-Greenstein g of the forward lobe (silver lining toward the key)
    glm::vec3 ambientTop{0.03f, 0.045f, 0.16f};
    glm::vec3 ambientBottom{0.012f, 0.012f, 0.05f};
    glm::vec3 warmColor{0.0f};        // the horizon's light on the cloud undersides and horizon-facing flanks
    glm::vec3 warmDirection{0.0f, 0.0f, 1.0f}; // toward the warm glow (normalised on load)
    float warmHeight = 1500.0f;       // metres above which the warm light no longer reaches
    float noiseScale = 0.004f;        // cycles per metre of the erosion noise
    float noiseAmount = 0.45f;        // how much of the density the noise can remove (0..1)
    glm::vec3 hazeColor{0.02f, 0.03f, 0.15f};
    float hazeDistance = 20000.0f;    // metres over which the cloud fades into the haze colour
    float powder = 0.6f;              // darkening of thin, unlit edges seen away from the key (0..1)
    std::uint32_t seed = 1;

    // ADR-2100
    CloudSea sea;
    std::vector<CloudGlow> glows;
    float glowGain = 1.0f;            // a multiplier over every glow (the route target for a global pulse)
    float glowOcclusion = 1.0f;       // how strongly cloud between a glow and a sample hides it (0 = not at all)
    // ADR-2104: a glow lights the cloud's structure. `glowBreakup` (0..1) concentrates it in pockets of the cloud's
    // coarse noise (at `glowBreakupScale` cycles per metre); `glowShadow` (0..4) darkens a sample by the cloud one tap
    // of `glowShadowDistance` metres toward the strongest glow. 0 = as before.
    float glowBreakup = 0.0f;
    float glowShadow = 0.0f;
    float glowBreakupScale = 0.012f;
    float glowShadowDistance = 18.0f;
    glm::vec3 drift{0.0f};            // metres per second the cloud's noise moves (wind)
    float density = 1.0f;             // a multiplier over all density (sea and lobes)
    float swell = 0.0f;               // 0..1: raises the sea's top and fattens the lobes (a bass target)
    float detailScale = 0.02f;        // cycles per metre of the edge-detail noise
    float detailAmount = 0.35f;       // how much of a thin edge the detail noise erodes (0..1)
    // ADR-2106: detail erosion in metres. Each lobe's surface is eaten inward by up to three octaves of billow noise
    // (inverted Worley: rounded heads) whose amplitude follows the lobe's size, the coarse two distorted by a curl-like
    // offset; under a lobe's middle the noise is inverted (wisps) and the edge softer, over it crisp cauliflower.
    // `erosion` 0 = off (the ADR-1289 soft ellipsoids).
    float erosion = 0.0f;             // 0..1: strength
    float erosionScale = 40.0f;       // metres: the coarse billow's wavelength (the mid octave is 1/3.3, the fine 1/10)
    float erosionDetail = 1.0f;       // 0..2: the mid and fine octaves' share
    float erosionCurl = 6.0f;         // metres: the distortion of the coarse octaves (tatters)
    float erosionFlatten = 0.4f;      // 0..1: lobes' lower halves squashed (flatter bases), times `erosion`
    int erosionOctaves = 3;           // 1..3: the offline-quality knob (3 = the fine octave too)
    // ADR-2115: the eroded edge's width, times its default (lam x 0.07 on a crown to lam x 0.28 under a base); below 1
    // the silhouette is crisper. Never narrower than a march pixel's footprint or half a step.
    float erosionEdge = 1.0f;
    // ADR-2115: the least share of the mid and fine octaves and of the crisp edge any lobe takes, whatever its own
    // `erode` (which still scales the coarse octave): a lobe held at a low share keeps its body but not a smooth skin.
    float erosionDetailFloor = 0.0f;
    // ADR-2106: the key's light. `lightSpacing` 1 = even taps (as before); 2 = taps spaced by the square of their
    // index and jittered (no hard lobe-silhouette shadows). `multiScatter` 0..1 adds Wrenninge-style multiple scattering.
    int lightSpacing = 1;
    float multiScatter = 0.0f;
    float resolution = 0.5f;          // the march's resolution, a fraction of the frame's (0.25..1)
    float temporal = 0.85f;           // the weight of the accumulated history (0 = none; up to 0.97)
    float minStep = 4.0f;             // metres: the shortest step
    float stepGrowth = 0.03f;         // a step is at least this fraction of its distance from the eye
    float maxDistance = 40000.0f;     // metres the march reaches
    // ADR-2109: ADR-1289's march -- `steps` even steps across the cloud's span, at full resolution. A clouds block
    // that names none of resolution, temporal, minStep, stepGrowth and maxDistance was authored for that march (the
    // biovalley shots), and reads with this on, so v2's distance-grown steps do not soften it. Saved as "evenSteps".
    bool evenSteps = false;
    // ADR-2102
    std::vector<CloudBeam> beams;
    float beamAir = 1.0f;             // the beams' scatter in clear air (a multiplier; 0 = none)
    float beamCloud = 1.0f;           // the beams' light on the cloud they pass through (a multiplier)
    CloudHalo halo;
    std::vector<CloudBob> bobs;       // ADR-2112
    CloudWisps wisps;                 // ADR-2113
    CloudChurn churn;                 // ADR-2119
    CloudVortex vortex;               // ADR-2120
    // ADR-2119: thin cloud takes the sky's colour -- a sample's radiance is pulled toward the haze colour by up to
    // this share where its density is low (a silhouette that melts into the air instead of a cut-out). 0 = off.
    float edgeAir = 0.0f;
    // ADR-2123 (Neon Dreams msg 178, "too blobby"): how the lobes meet. `lobeBlend` (0..1) mixes the union from the
    // hard max of the lobes' densities (0, as before: each lobe a separate ball, creased where two meet) toward their
    // soft sum (a + b - ab: two soft edges that overlap fill the crease between them). `lobeMist` (0..1, a share of the
    // lobe's density) is a thin, noise-broken mist round every lobe and through its eroded hollows, out to
    // `lobeMistReach` (a fraction of the radius) past its surface, so neighbouring lobes are joined by air with some
    // cloud in it instead of clear sky. 0 = off (the default; scenes without it draw as before).
    float lobeBlend = 0.0f;
    float lobeMist = 0.0f;
    float lobeMistReach = 0.0f;

    [[nodiscard]] bool active() const { return enabled && (!lobes.empty() || sea.enabled); }
    // ADR-2235 (R4 A): how many frames an offline render must play before a range for the clouds' temporal
    // history to hold what a render from 0 would hold, to within a quarter of an 8-bit level. The resolve blends
    // weight `temporal` of the history (clamped to 0.97 as the renderer clamps it), so a history started N frames ago
    // differs from a converged one by at most temporal^N of the full range: N = ceil(log(1/1024) / log(temporal)).
    // 43 frames at the default 0.85, 0 when the clouds are inactive or carry no history.
    [[nodiscard]] std::uint32_t historyPreRollFrames() const;
    [[nodiscard]] Result<void> validate() const;
    // `base` is the scene file's directory, against which `source` is resolved.
    [[nodiscard]] static Result<Clouds> fromJson(const nlohmann::json& j, const std::filesystem::path& base);
    [[nodiscard]] nlohmann::json toJson() const;
};

// Reads a lobes file's masses (`{"masses": {name: [ {c, r, scale, density, soft}, ...]}}`), or a bare array of lobes.
[[nodiscard]] Result<std::vector<CloudLobe>> readCloudLobes(const nlohmann::json& j,
                                                            const std::vector<std::string>& masses);

inline constexpr std::size_t kMaxCloudLobes = 8192; // ADR-2112 (was 4096)

// ADR-2100: the block's live knobs (`clouds/<leaf>`, `clouds/glow/<i>/intensity|color`; ADR-2102 adds
// `clouds/beam/<i>/intensity`, `clouds/beamAir`, `clouds/beamCloud`, `clouds/halo/intensity`). Each default is the block's
// own value, so registering them changes no picture.
struct CloudParameters {
    std::vector<params::IParameter*> all;
    std::size_t floats = 0;  // the leading float parameters (in kCloudFloats order)
    std::size_t vectors = 0; // then the vec3s (in kCloudVectors order)
    std::size_t lifts = 0;   // where the formations' lifts begin, in the order of `Clouds::bobs`
                             // then two per glow: intensity, colour; then (ADR-2102) beamAir, beamCloud,
                             // halo intensity, one per beam: intensity
};
// ADR-2102: the direction of arm `arm` of `beam` at `seconds` on the timeline (unit, toward where the light goes).
[[nodiscard]] glm::vec3 cloudBeamDirection(const CloudBeam& beam, int arm, double seconds);
[[nodiscard]] CloudParameters registerCloudParameters(params::ParameterSet& params, const Clouds& rest,
                                                      const std::string& prefix);
void applyCloudParameters(const CloudParameters& p, const Clouds& rest, Clouds& live);

} // namespace avgen::scene
