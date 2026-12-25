#pragma once

// How a water surface looks (ADR-099). Its own header, and in `scene` rather than in `world`,
// because two things need it that are on opposite sides of that line: a `world::TerrainSettings`
// authors it, and a `scene::Scene` carries it to the renderer. `world::WaterSettings` is an alias
// of this, so terrain still reads the way it always did.
//
// The map decides where water *is* (world/world_map.hpp) and `world::WaterFlowSettings` decides
// which way it runs (world/water.hpp); this decides what it looks like.
//
// Only the first block existed before ADR-099, when water was a depth-coloured opaque sheet drawn
// through the general material interpreter. Everything below it is what a *surface* needs and a
// material program cannot reach: the scene's own depth (for thickness, and so for a shoreline that
// is not the mesh's silhouette), the environment cube (for a reflection), and a normal that moves.

#include "core/error.hpp"

#include <glm/glm.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace avgen::scene {

struct WaterSettings {
    bool enabled = true;
    float shallow = 2.2f;                       // metres of depth over which the colour reaches deep
    glm::vec3 shallowColor{0.045f, 0.16f, 0.15f}; // linear; the edge, where the bed shows through
    glm::vec3 deepColor{0.004f, 0.020f, 0.043f};  // linear; the channel
    float roughness = 0.06f;                    // low: water is a mirror before it is a colour
    float emissiveIntensity = 0.0f;             // for a world whose water carries light
    glm::vec3 emissiveColor{0.0f};

    // ---- transparency -------------------------------------------------------------------------
    // Metres of water the bed stays visible through. This is what makes the surface a volume: a
    // fragment's opacity comes from how much water the view ray crosses before it reaches the bed,
    // so the same sheet is nearly clear in the shallows and solid in the channel *without* the mesh
    // knowing where its own edge is. Beer-Lambert: alpha = 1 - exp(-thickness / clarity).
    float clarity = 1.35f;
    float maxOpacity = 0.94f;   // the deepest water still lets a little through; 1 reads as paint
    // Metres of *vertical* depth the surface additionally fades out over as the water gets thin.
    // This is the shoreline: a hard waterline is the loudest tell that water was laid over the
    // world, and it is hard because the mesh ends, not because the water does.
    float edgeFade = 0.75f;

    // ---- surface ------------------------------------------------------------------------------
    // Reflectance at normal incidence, 0..1. Water's real value is 0.02 and this is deliberately
    // not it: see shaders/water.wgsl. 0 gives physical water, which at the angle a camera looks at
    // a river from is a black bed with a five-per-cent sky on it.
    float fresnel = 0.20f;
    glm::vec3 reflectionTint{0.55f, 0.72f, 0.95f}; // the sky's colour as this water returns it
    float reflection = 1.6f;     // multiplies the environment reflection
    float specular = 1.6f;       // the moon's own glint, over the reflection
    // Ripples (§11): three layers, not one scrolling texture. `rippleScale` is the coarsest layer's
    // frequency in cycles per metre; each layer above it is finer, shorter-lived and travels at its
    // own speed, so the pattern never repeats visibly and never reads as one sheet being dragged.
    // `rippleSpeed` multiplies the body's own flow speed.
    float ripple = 0.95f;        // normal amplitude, 0 = glass
    float rippleScale = 0.42f;
    float rippleSpeed = 1.0f;
    float chop = 0.35f;          // how much the layers travel *across* the flow as well as along it

    // ---- shoreline (§10) -----------------------------------------------------------------------
    float foam = 0.55f;          // how bright the waterline band is, 0 = none
    float foamWidth = 0.42f;     // metres of water depth the band covers
    glm::vec3 foamColor{0.70f, 0.88f, 0.92f};
    // Metres of world-space distortion applied to the point the depth behind the water is read at.
    // It breaks the waterline up without a second geometry pass, and it is the only refraction
    // here: the colour behind the water arrives through the blend, not through a copy of the frame.
    float refraction = 0.22f;

    // ---- life (§16) ----------------------------------------------------------------------------
    // Bioluminescence *under* the surface: sparse patches that drift with the current and show only
    // through water deep enough to hold them. Sparse on purpose -- the brief is "the viewer should
    // occasionally notice there is something glowing underneath", not a lit river.
    float glow = 0.0f;
    glm::vec3 glowColor{0.20f, 1.0f, 0.72f};
    float glowScale = 0.16f;     // cycles per metre of the patch field
    float glowCoverage = 0.30f;  // how much of the channel lights up, 0..1
    float glowDepth = 0.55f;     // metres of water below which the patches start to show
    // Surface sparkle: a high-frequency glint riding the ripples, for the top of the mix.
    float sparkle = 0.0f;
    glm::vec3 sparkleColor{0.75f, 0.95f, 1.0f};
    // A whole-surface swell, in metres of vertical displacement, for a transition event. Zero
    // unless something is driving it; it is a modulation target, not a look.
    float swell = 0.0f;
    // Whitewater on steep water (ADR-985): how bright the streaks a falls carries are, in the foam's
    // colour. Only a surface steeper than 20 degrees down its own flow has any (all of it past 30); flat
    // water is untouched whatever this is. 0 = a steep reach shaded about its own plane with no whitewater.
    float cascade = 0.0f;

    // ---- flowing sheets (ADR-3182) ----------------------------------------------------------------------
    // Metres per second of a glTF water sheet's ordinary midstream current. A sheet made from a path by
    // scene.create_water carries its flow lanes on its vertices (direction down the path, speed as a multiple of
    // this: faster on steps and narrows, slower at the banks), so this is what sets the whole stream going. A plain
    // sheet has no direction and drifts along +X at this speed. 0 (the default) is still water, the slow drift a
    // sheet always had. A terrain's water ignores it: its speed comes from its own water courses.
    float flow = 0.0f;
    // ---- whitewater (ADR-3183) ---------------------------------------------------------------------------
    // Foam a moving current makes, over the shoreline's band: a lip on the upstream face of anything standing in the
    // water and a trail of streaks behind it, and froth where the current runs fast (a riffle, the churn below a
    // falls). 0 (the default) draws none and the surface is the bytes it was. Flowing water only: it scales with the
    // speed, so still water stays clean.
    float whitewater = 0.0f;
    float wakeLength = 3.0f;     // metres a wake trails behind what made it (0.5..20)
    // ---- splash (ADR-3199) ---------------------------------------------------------------------------------
    // What a falls does where it lands, set on the sheet that falls: a boil of foam and rings on whatever water lies
    // there, and spray above it, in this sheet's foam colour. The foot is found from the sheet's own shape: any part of
    // it steeper than 45 degrees and at least 0.15 m tall. The size goes with the drop. 0 (the default) draws none.
    float splash = 0.0f;

    // ---- tears (ADR-916) ------------------------------------------------------------------------
    // Thin, stepped seams across the surface in which the ripples are compressed into dense parallel
    // stripes. Off at 0, where the surface is byte-identical to one with no tears at all.
    //
    // Every one is a control under `nodes/<terrain>/water/tears/` -- amount, shear, coverage, step
    // size, spacing, stretch, follow the wind, direction, drift, wind -- but only the first three are
    // routable. The rest are `modulatable = false`: `tearCell`, `tearSpacing` and `tearStretch` rescale
    // the seam lattice about the world origin and the direction turns it there (at 350 m out, a 1%
    // change moves a seam 3.5 m, so a route would make every seam jump); `tearDrift` multiplies the
    // timeline second; and `tearWind` is how much the wind drives the seams, a choice rather than a
    // signal -- to make the music move them through the wind, route the wind (`scene/windSpeed`,
    // `scene/wind/gustAmount`), which moves the grass on the bank with them.
    float tears = 0.0f;          // ripple amplitude a seam adds on top of `ripple`; 0 = no tears
    float tearShear = 3.0f;      // metres of ripple packed into a seam's band (0..8)
    float tearCoverage = 0.35f;  // roughly the share of the seam network that shows (0..1)
    float tearCell = 1.2f;       // metres: the lattice the seams step along; a band is one or two cells
    float tearSpacing = 40.0f;   // metres between neighbouring seams
    float tearStretch = 3.0f;    // how many times longer a seam runs along its direction than across
    bool tearFollowsWind = true; // the seams run along the scene wind ("tearDirection": "wind")...
    float tearAngle = 0.0f;      // ...or along this, radians about +Y (0 = +X, pi/2 = +Z), within a turn
    float tearDrift = 0.15f;     // metres per second the seam lattice drifts along its direction
    float tearWind = 0.6f;       // how much the local wind's strength and gusts tighten the seams (0..1)

    // ---- cinematic (ADR-1286) -------------------------------------------------------------------
    // An optional higher-quality path for offline shots. Any of these above 0 draws the surface with the
    // cinematic pipeline, which takes a copy of the lit opaque frame just before the water: the surface
    // reflects it (screen-space, marched against the linear depth, the environment where the ray leaves the
    // frame) and sees the bed through it (refracted, absorbed per channel over the path). All 0 is the
    // surface as it was, drawn by a shader with the cinematic code compiled out.
    float ssr = 0.0f;            // how much of the reflection the frame itself supplies (0..1)
    float ssrDistance = 60.0f;   // metres a reflected ray marches
    float ssrSteps = 48.0f;      // march steps (8..160)
    float ssrGain = 1.0f;        // the frame's reflection, multiplied (the environment keeps `reflection`)
    float transmission = 0.0f;   // 0 = the old alpha over the bed, 1 = the bed refracted and absorbed here
    glm::vec3 absorption{0.45f, 0.30f, 0.12f}; // per metre of path, linear: red goes first
    float undulation = 0.0f;     // a broad swell under the ripples (normal amplitude)
    float undulationScale = 0.07f; // its frequency, cycles per metre along the flow
    float roughnessVariation = 0.0f; // calm (glassy) and ruffled (rough) regions (0..1)
    float streak = 0.0f;         // normal spread along the view: lights reflect as vertical streaks (0..2)
    float reflectionRays = 1.0f; // rays per pixel the frame reflection takes (1..16)
    float tintPatches = 0.0f;    // broad patches of `reflectionTint2` over the environment reflection (0..1)
    glm::vec3 reflectionTint2{0.45f, 0.3f, 1.0f};
    float tintPatchScale = 0.05f; // their frequency, cycles per metre
    float glints = 0.0f;         // fine sparks in the colour of what the reflection found (0..50)

    // ---- flow streaks (ADR-1643) -----------------------------------------------------------------
    // A long exposure of moving water: fine streak lines along the river's own flow lines (the lanes of the channel
    // position its vertices carry, so they curve with every bend and narrow with the channel), lit in stretches
    // carried downstream at the river's speed, in three palette colours with white cores. 0 (the default) draws
    // none, with the streak code compiled out; above 0 the surface is drawn by the cinematic pipeline with the
    // streaks in. Flowing water only: a still body has no current to draw out.
    float flowStreaks = 0.0f;    // brightness of the streaks (0 = off; 0..20)
    float streakDensity = 0.35f; // the share of each lane's length that is lit (0..1)
    float streakLength = 12.0f;  // metres a lit stretch runs along the flow, roughly (0.5..200)
    float streakLines = 160.0f;  // lanes from bank to bank (4..2000): the channel's width / lines is a streak's width
    float streakSpeed = 1.0f;    // how fast they travel, as a multiple of the water's own speed (0..8)
    float streakHighlight = 0.5f; // white at the brightest cores (0..4)
    float streakColorScale = 0.02f; // cycles per metre at which the lanes' colours drift (0.001..10)
    glm::vec3 streakColor1{1.0f, 0.45f, 0.8f};  // pink
    glm::vec3 streakColor2{0.25f, 0.95f, 0.85f}; // teal
    glm::vec3 streakColor3{0.7f, 0.55f, 1.0f};  // lavender

    // ---- sky mirror (ADR-1650) ---------------------------------------------------------------------
    // The sky the frame drew -- an aurora, a comet, the sky layer itself -- reflected in the water, which neither the
    // screen-space march (the sky's depth is 1e7, so a ray never lands behind it) nor the environment cube (no sky
    // effect in it) can show. Where a reflected ray points up, the surface reads the copy of the frame at that
    // direction's vanishing point on screen, faded out toward the frame's edges and where the copy shows something
    // near. One tap. Independent of `ssr`: on at `ssr` 0 (and so at the live ladder's Emergency). 0 (the default)
    // draws none, with the code compiled out; above 0 the surface is drawn by the cinematic pipeline with it in.
    float skyMirror = 0.0f;      // how much of the reflection the drawn sky supplies where it is trusted (0..1)

    // ---- the frame's reflection, shaped (ADR-2021) -----------------------------------------------------
    // Three controls on what the march and the sky mirror return. Their defaults are the reflection as it was, to the
    // byte. `reflectionTint` and `reflection` colour and scale the environment's sample only; these act on the frame's.
    glm::vec3 ssrTint{1.0f, 1.0f, 1.0f}; // the march's and the mirror's reflection, multiplied per channel (0..4)
    float ssrBlur = 1.0f;        // how much `roughness` blurs a march hit (0 = a mirror; 1 = as before; 0..4)
    float ssrEdgeFade = 0.06f;   // the share of the frame's width over which the march and the mirror fade to the
                                 // environment at the left and right edges (0.001..0.25)

    // ---- blended meshes in the reflection (ADR-2022) ---------------------------------------------------
    // The frame copy the cinematic water reflects is taken before anything blended is drawn, so an alpha-blended
    // waterfall, spray or glass is never in it. On, the frame's blended meshes are drawn a second time into the copy
    // (after it is taken, before the water), so the march and the sky mirror see them, translucency and all. The
    // frame itself is drawn exactly as before. Frame-wide: any cinematic surface asking for it puts them in the one
    // copy every surface reads. Off (the default): no extra pass, and the copy is the texture it was.
    bool reflectBlended = false;

    [[nodiscard]] bool cinematic() const {
        return ssr > 0.0f || transmission > 0.0f || undulation > 0.0f || roughnessVariation > 0.0f ||
               tintPatches > 0.0f || flowStreaks > 0.0f || skyMirror > 0.0f;
    }

    [[nodiscard]] Result<void> validate() const;
    [[nodiscard]] std::uint64_t structuralHash() const;
};

// How many water surfaces one scene may carry: the renderer's uniform slots (`rendering::kMaxWaterMaterials` is this
// number). Here, in `scene`, so a scene file that asks for more can be refused where it is read (ADR-2020) instead of
// the ninth surface quietly drawing with the first one's settings.
inline constexpr std::uint32_t kMaxWaterSurfaces = 8;

// One water surface in a scene, as the renderer receives it. `program` is the material-program name
// the water entities of this surface carry, which is how a draw finds its settings without an index
// on every entity in the world.
struct WaterSurface {
    std::string program;
    WaterSettings settings;
    // Metres per second of the quickest body in the world this surface belongs to. The vertex's
    // speed lane is a fraction of it, so the shader needs it to get back to metres per second. A glTF
    // sheet's lanes (ADR-3182) are multiples of its ordinary speed instead, up to kWaterLaneHeadroom on a falls.
    float fastestFlow = 0.55f;
    // ADR-2021: whether the surface's pixels carry its entity's identifier in the ids target (and so the id AOV).
    // A terrain's water leaves the bed's identifier there, as it always has (ADR-035); a gltf water material is an
    // object of the asset, and claims its own pixels.
    bool writesIds = false;
};

} // namespace avgen::scene
