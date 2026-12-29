#pragma once

// Quality tiers (ADR-035). A tier scales sample counts, resolutions and history lengths only:
// the scene, its parameters and its determinism are identical across tiers, so an offline render
// of a world matches the preview frame by frame except in noise and resolution of the auxiliary
// passes. The tier is plain data so tests, the render job and the UI can all set it.

#include <cstdint>
#include <string_view>

namespace avgen::rendering {

// ADR-2205: Preview is named "preview" only. It once also answered to "editor", which now names nothing: the editor's
// Draft view (ADR-2200) is a different axis, not this tier.
enum class QualityTier : std::uint8_t { Preview, Realtime, High, Offline };

[[nodiscard]] constexpr const char* qualityTierName(QualityTier tier) {
    switch (tier) {
    case QualityTier::Preview: return "preview";
    case QualityTier::Realtime: return "realtime";
    case QualityTier::High: return "high";
    case QualityTier::Offline: return "offline";
    }
    return "realtime";
}

[[nodiscard]] constexpr bool qualityTierFromName(std::string_view name, QualityTier& out) {
    for (const auto tier : {QualityTier::Preview, QualityTier::Realtime, QualityTier::High, QualityTier::Offline}) {
        if (name == qualityTierName(tier)) {
            out = tier;
            return true;
        }
    }
    return false;
}

// ---- material tiers (Phase D, ADR-133) ---------------------------------------------------------
//
// How expensively one *draw* is shaded, as opposed to how finely the frame's shared passes are
// sampled. The two are orthogonal on purpose (Deliverable 5 §5.3): an object can be geometrically
// simplified without being shaded cheaply and the reverse, and conflating them is how quality
// settings become a single unusable slider.
//
// The ladder is monotone -- every rung removes work the rung above it did and adds nothing -- and
// it is deliberately short. Risk 7 in the plan is shader variant explosion; three rungs selected by
// a *uniform* value inside one shader is not a variant at all, which is the other reason for this
// shape. ADR-118 is the reason it must be uniform: a lane-varying branch around a loop with a
// dependent texture load in it measured 4.4% *slower* than the loop it skipped, so a per-fragment
// tier would be a pessimisation. A tier is per draw, so the branch is wave-uniform by construction.
enum class MaterialTier : std::uint8_t {
    Full = 0,          // every light in the froxel, every shadow term, IBL, normal map, AO
    ReducedLights = 1, // the local-light loop capped; no contact march on local lights
    Flat = 2,          // no shadow terms, no specular, no AO, no IBL, the local cap tightened
};

[[nodiscard]] constexpr const char* materialTierName(MaterialTier tier) {
    switch (tier) {
    case MaterialTier::Full: return "full";
    case MaterialTier::ReducedLights: return "reduced";
    case MaterialTier::Flat: return "flat";
    }
    return "full";
}

// Everything a tier scales. Resolutions are in texels, counts in samples/steps.
// ADR-1024: the FXAA strength the live editor's "Live anti-aliasing: FXAA" sets as its floor.
// ADR-059's own recommendation ("0.75 is a good default ... above that the filter starts to soften
// real detail as well as the edges"), and within 0.2 of what GV3 and the Tree of Life author.
inline constexpr float kLiveAntialiasFloor = 0.75f;

// ADR-3191: steps of the shadow march through a placed volume that shades itself, by tier.
[[nodiscard]] constexpr std::uint32_t volumeShadowStepsForTier(QualityTier tier) {
    switch (tier) {
    case QualityTier::Preview: return 0;
    case QualityTier::Realtime: return 2;
    case QualityTier::High: return 4;
    case QualityTier::Offline: return 8;
    }
    return 8;
}

struct QualitySettings {
    std::uint32_t shadowResolution = 2048; // one cascade / spot map, square
    std::uint32_t cascadeCount = 3;
    // ADR-3376: the most cascades a frame may have, whatever the scene asks for. A scene's `shadowCascades` can raise
    // `cascadeCount` and never lower it, so what has to be able to lower it -- the live quality ladder, Draft -- says so
    // here. 4 (neutral) at every tier.
    std::uint32_t cascadeCeiling = 4;

    // ADR-112: the largest world size one shadow-map texel of the *coarsest* cascade may cover, in
    // metres, at the reference resolution `kShadowRangeReference` (2048). The shadowed range is
    // chosen to honour it -- see `directionalShadowRange`.
    //
    // Read it as "how small a thing may be and still cast": a caster has to be a few texels across
    // to survive the PCF filter, so 8 cm is about a 30 cm object at the far end of the range, which
    // is a rock or a fence post. Raising it lengthens the range and coarsens the far shadows;
    // lowering it does the reverse.
    //
    // A tier with a smaller or larger map keeps the same shadowed *range* and gets a proportionally
    // coarser or finer texel. Where the shadows stop is composition, and it must not move between a
    // preview and a final.
    //
    // The range is the only lever on the coarsest texel there is. A camera frustum widens linearly
    // with distance, so the last cascade's world width is proportional to how far it reaches
    // whatever the split scheme does, and its texel is that width over the resolution. Measured on
    // the real fit at a fixed range, the coarsest texel moves by under 15% as the split lambda
    // sweeps 0.5 to 1.0, and by under 15% between two, three and four cascades.
    //
    // Zero switches the rule off and restores the pre-ADR-112 range, which was three scene radii.
    float shadowTexelTarget = 0.08f;

    std::uint32_t shadowPcfTaps = 12;
    // NOT READ. The §15 parity audit grepped every field here for a reader and found none: the
    // How many taps the PCSS blocker search takes, through `ShadowUniforms::info2.x` (ADR-227).
    // Its own budget rather than the filter's, because they are two costs: the search is
    // uninterpolated `textureLoad`s over a fixed radius and ADR-111 measured it as the largest
    // single contributor to the shadow mask's residual, while the filter is hardware comparison
    // samples over a radius the search chose. Clamped to 1..32 where it is written.
    //
    // Only the High tier sets the two differently today (20 PCF, 16 blocker), so this moves one
    // tier's picture and no other.
    std::uint32_t pcssBlockerTaps = 12;
    bool softShadows = true;               // percentage-closer soft shadows for the key light
    std::uint32_t contactSteps = 12;       // screen-space contact-shadow march
    bool contactShadows = true;
    bool plantsLean = true;                // ADR-3235: plants bend aside from what passes. No tier turns it off; an arm does
    std::uint32_t aoSlices = 3;            // GTAO direction slices
    std::uint32_t aoStepsPerSlice = 6;
    bool ambientOcclusion = true;
    float aoResolutionScale = 0.5f;        // half resolution + bilateral upsample
    // Temporal accumulation length. 0 is **stateless** (ADR-2218): no history, a fixed sample pattern and a
    // depth-aware spatial resolve instead, so a frame's AO depends on that frame alone. No tier sets 0: an offline
    // render JOB is stateless whatever its tier (`SceneRenderer::offlineDeliverable`), and the live view and the editor
    // keep history at every tier.
    std::uint32_t aoHistoryFrames = 8;
    // Diagnostic only (the `aohistory64` arm, ADR-2218's reference): keep AO history even in an offline render job,
    // so the converged temporal picture can be rendered through the same path as the stateless one it is judged
    // against. No tier sets it; a deliverable must not.
    bool aoHistoryInRenders = false;
    // ADR-410: the fraction of the scene's resolution the temporal history ring is stored at.
    // Placed here beside `aoHistoryFrames` and `volumeResolutionScale` because those two are the
    // existing precedents for exactly this pair -- a temporal accumulation count and a
    // fraction-of-scene-resolution auxiliary buffer -- and the header's own opening sentence has
    // always said a tier scales "sample counts, resolutions and history lengths".
    //
    // Halving the linear resolution quarters the memory, and the ring's contents are about to be
    // blurred, smeared or advected, so this is the cheapest lever the family has. The *length* of
    // the history is NOT a tier setting: it is the effect's declared bound, and shortening it
    // between a preview and a final would change the picture rather than its sampling. §18 allows
    // a tier to scale resolution and sample counts; it does not allow it to remove an artistic
    // control, and how far an echo reaches is one.
    float temporalHistoryScale = 0.5f;
    // ADR-1065: the tap counts of the multi-tap post effects (the sort's march, the radial blur, the spectral
    // split): a sample count, which a tier may scale. 0.5 at Preview; the amounts and lengths are never touched.
    float postEffectTapScale = 1.0f;
    // ADR-087: the fraction of the scene's resolution the directional lights' combined shadow term
    // (cascade lookup + contact march) is computed at, before a bilateral upsample in the lit
    // pass. 1.0 means "no mask pass": the lit pass computes the term per pixel, exactly as it did
    // before the mask existed, which is what keeps offline renders unchanged.
    float shadowMaskScale = 0.5f;

    // ADR-3376: whether a far shadow cascade keeps the shadows of what stands close to a surface: a smaller bias and a second
    // look. The mask pass takes both; where there is none (`shadowMaskScale` 1), a full-size pass of its own does, and the lit
    // pass takes the darker of that and its own term. Off at High, for its cost.
    bool closeCasterShadows = true;

    // ADR-255, DIAGNOSTIC ONLY: build the mask at full resolution *and let the lit pass read it*,
    // whatever `shadowMaskScale` says. No tier sets this and nothing ships with it. It exists so
    // the question ADR-087 answered by assertion -- whether the mask is "exactly the combined
    // visibility the lit pass would otherwise compute" -- can be answered by a difference between
    // two frames instead. Reached as `--quality-arm maskconsume`.
    bool shadowMaskFullConsume = false;

    // ADR-139: the fraction of the scene's resolution the volumetric march (shaders/volume.wgsl
    // `fs_volume`) runs at, before the depth-aware upsample the composite pass does. 0.5 is the
    // half-resolution march ADR-032 shipped with and is what every tier below High still uses.
    // 1.0 means "march per pixel": the composite's bilinear footprint collapses to the one texel
    // under the pixel with weight 1, so the upsample becomes an exact copy rather than a filter.
    //
    // This is the volumetric equivalent of `aoResolutionScale` and `shadowMaskScale`, and it is
    // here rather than in the scene because it is a *quality* decision and not a compositional
    // one: the fog a scene authors -- its density, colour, height and extent -- is identical at
    // every scale, and only how finely it is sampled moves. A scene may not set it (§49: a
    // scene-specific quality reduction is the thing that rule forbids).
    float volumeResolutionScale = 0.5f;
    // ADR-139: multiplier on the scene's authored `Environment::volumeSteps` -- the number of
    // samples the march takes along each ray. Resolution and step count are the volume's two
    // independent scalability axes and they buy different things: resolution trades spatial
    // detail at silhouettes, steps trade depth banding along the ray. 1.0 is the authored count.
    // Offline never scales either (§5.9).
    float volumeStepScale = 1.0f;
    // ADR-3383: the march may be drawn by a pipeline without the features the frame does not use. Every live tier.
    // Offline keeps the general one: the same arithmetic in a shorter program may round the last bit another way, and
    // an offline picture does not move.
    bool volumeSpecialised = false;

    // ---- ADR-919: floors under the sample counts a scene authored --------------------------------
    //
    // A scale multiplies what the scene asked for and so can only ever be as good as the scene's
    // own number: offline's `volumeStepScale` of 1 rendered Glowmere Valley 3's final with the 12
    // march steps its preview was tuned at, its textures at the engine's fixed 8x anisotropy and
    // its visible sky out of a 128 px cube magnified about 38x at 4K. A floor raises what is below
    // it and leaves alone what is above, so a scene that authored more keeps more, and it changes
    // how finely the picture is sampled -- never what it is. Zero means no floor.
    //
    // Each floor is logged where it takes effect, from and to, so a render says what it raised.
    std::uint32_t volumeStepFloor = 0;   // the march takes at least this many steps (when it runs)
    // ADR-3191: a placed volume that shades itself marches toward the light this many steps a sample (0 = none shaded,
    // whatever its own selfShadow says), and `volumeShadowedMax` is how many placed volumes may be shaded at once (0 =
    // every one). A tier's cost lever, never what the volume is: Preview 0, Realtime 2, High 4, Offline 8, and only the
    // live tiers cap the count at one -- the nearest to the camera. An offline deliverable lifts the cap (the renderer).
    std::uint32_t volumeShadowSteps = 8;
    std::uint32_t volumeShadowedMax = 0;
    // ADR-2213: volumetric lighting's sampling -- resolutions and sample counts only, so a tier never changes
    // whether a light lights the air, whether the air is shadowed, or what the air is. The grid's xy is the
    // frame's size over `volumetricLightTile` (pixels per froxel), its z `volumetricLightSlices`;
    // `volumetricLightSubsamples` stratified samples per froxel (fixed offsets, no history, ADR-2212);
    // `volumetricLightLocalLights` a froxel's clustered lights (the march's cap is 6). The shadow tap is NOT a tier
    // field: every tier takes the same 2x2 box, because the first gate measured the tap count moving the picture
    // (ADR-2213's tier finding), which a sampling lever must not.
    // Realtime is 160x90x64 at 1080p.
    float volumetricLightTile = 12.0f;
    std::uint32_t volumetricLightSlices = 64;
    std::uint32_t volumetricLightSubsamples = 2;
    std::uint32_t volumetricLightLocalLights = 8;
    std::uint32_t textureAnisotropy = 8; // material textures' anisotropic filtering (the old fixed 8x)
    // ADR-3147: parallax occlusion mapping's sample counts. `parallaxSteps` is the most steps the view ray takes into a
    // height map (a view straight down the normal takes a quarter of them); 0 draws a height-mapped surface flat, with
    // its normal map, which is the Preview tier's choice (as it skips the contact march). `parallaxShadowSteps` is the
    // march toward each of the first two directional lights that shadows the grooves (0 = no self-shadowing).
    std::uint32_t parallaxSteps = 12;
    std::uint32_t parallaxShadowSteps = 6;
    // ADR-3150: the same two marches on a terrain's height-mapped ground. Each step reads both sets' heights (hex-tiled,
    // up to three reads each), so a terrain step costs several of a model's and the ladder is its own. 0 = the blend only,
    // which is Realtime's choice: the march measured 1.2 ms (walking) to 3.9 ms (the floor filling the frame) at 1080p,
    // over the live budget, so the live view draws the height blend and High and Offline draw the relief.
    std::uint32_t reliefSteps = 0;
    std::uint32_t reliefShadowSteps = 0;
    std::uint32_t skyCubeFloor = 0;      // the procedural sky's cube and its prefiltered specular
                                         // cube, whose first mip IS the visible sky, are at least
                                         // this many texels a face (0 = 256 and 128, the defaults)

    // ADR-390 §7. Multipliers on the Cosmic Ocean's sample counts: `cosmicOctaveScale` on the
    // nebula octave ceiling, `cosmicSampleScale` on the planet and dust cell neighbourhoods.
    //
    // A tier may scale sample counts and may NOT remove an artistic control -- the same rule
    // `volumeStepScale` states above. Preview turning the dust off is a sample count of zero
    // reached through a field an artist can also reach; it does not hide a knob.
    //
    // Deliberately absent: a `cosmicResolutionScale`. ADR-390 §6 measured that the resolution lever
    // is not needed here, and a lever whose only justification is symmetry with the volume pass is
    // a lever that will be tuned by somebody who has measured neither.
    float cosmicOctaveScale = 1.0f;
    float cosmicSampleScale = 1.0f;

    // ADR-450. The fraction of the frame's resolution the Cosmic Ocean's two nebulae are evaluated
    // at. 1.0 evaluates them in the main draw; below that they go through a small offscreen pair
    // and are sampled back bilinearly.
    //
    // ADR-390 §6 rejected this lever on an estimate and ADR-450 reverses that with a measurement:
    // the nebulae are 1.44 ms of the effect's 2.56 ms at 1080p, 56% of it, and they are also the
    // lowest-frequency thing in the frame -- which is the combination a resolution lever is for.
    // The other strata stay at full resolution because a star IS a high-frequency feature and
    // halving its resolution is how a star field starts to crawl.
    //
    // Deliberately a fraction and not a bool, so that quarter and half are two arms a measurement
    // can compare rather than one switch somebody guessed at.
    float cosmicNebulaScale = 1.0f;

    // ADR-382, the brief's §18 quality ladder. Multiplier on every particle system's `spawnRate`;
    // capacity is untouched, because changing it destroys and recreates the pool (ADR-015) and a
    // tier change would then empty every system mid-shot.
    //
    // WHAT NOT TO REACH FOR, and the reason this comment exists: **the volume's step count is not
    // the lever it looks like.** Measured on the Tree of Life's cosmic vortex, minima of three runs
    // at 1920x1080: 1 km march at 32 steps is 14.615 ms and at 48 steps is 14.549 -- inside the
    // noise -- while a 4 km march at 48 steps is 12.911, *cheaper* than the 1 km one. The volume's
    // cost is how many pixels have non-zero density and therefore evaluate their noise, not how far
    // or how finely the ray is marched. `volumeResolutionScale` is what moves that number;
    // `volumeStepScale` buys depth banding back and almost no time. Everybody reaches for the step
    // count first, so it is written here rather than in an ADR nobody will open.
    //
    // ADR-577: **"almost no time" does not generalise to a scene with a PLACED MEDIUM.** The
    // sentence above was measured against the environment fog, whose cost is dominated by how many
    // pixels have non-zero density rather than by the step count -- which is ADR-374's finding and
    // is why it is quoted here. A fog bank is the other regime: measured with the engine's own
    // interleaved A/B on a bank scene, three pairs of 120 frames, halving the steps took
    // `volume.march` from **15.14 ms to 10.81 ms -- 28%**, with every pair positive and the
    // machine holding still.
    //
    // And what it costs is the brief's §29, which calls the artefact mandatory to avoid: at 16
    // steps and an optical depth of 12 the march's animated grain reaches **1% of the medium's
    // brightness**, about 2.6 levels of 255 and visible as crawl. At 32 it is 1e-4. So Preview's
    // 0.5 is a real trade and not a free saving -- 28% against visible grain on thick media -- and
    // it is left at 0.5 deliberately: an interactive tier's quality is the artist's call to feel.
    //
    // ONLY PREVIEW REDUCES THIS. Realtime is the reference live picture, and a tier that silently
    // removed 40% of every existing scene's particles would be changing what the engine looks like
    // by default rather than offering a cheaper view of it -- `tests/rendering/test_particles_gpu`
    // caught exactly that, its CPU emission model reading 18 alive where it predicted 31.
    //
    // §18 also forbids something these must not become: a tier may scale resolution, sample counts
    // and particle counts, and may NOT remove an artistic control. A Preview that hides the
    // vortex's colour knobs is a different product, not a cheaper one -- which is why every field
    // here is a renderer setting and none of them is a parameter's visibility.
    float particleSpawnScale = 1.0f;

    bool clusteredLighting = true;         // false = the 8-light uniform fallback path
    // Raymarched SDFs in the shadow-map pass. Was also unread until the same audit: the shader
    // derived its own budget as `maxSteps / 4` and these four numbers evaluated to nothing.
    std::uint32_t sdfShadowSteps = 24;
    // ADR-1165: the raymarched casters' shadow resolution, as a divisor of the shadow map's (1 = full, 2 = half,
    // 4 = quarter, never below 512 texels). Each SDF caster costs (texels it covers) x (steps) x (its nodes) per view,
    // and ADR-1160 made that the light's true view: on DIGITAL MOSH it was 27 ms of an 83 ms Ultra frame. The march
    // goes to a low layer and is composited (nearest) into the map; the filtering hides the coarser silhouette.
    // Offline keeps the full-resolution march.
    std::uint32_t sdfShadowScale = 2;

    // ---- material tiers (ADR-133) --------------------------------------------------------------
    //
    // `materialTiers` is whether importance-driven *assignment* runs at all; `forcedMaterialTier`
    // is the tier every draw is at least, whatever importance says, and is what an A/B arm and the
    // debug UI move. Offline sets `materialTiers = false` and `forcedMaterialTier = Full`, which is
    // the §5.9 guarantee spelled as data rather than as a special case in the assignment code.
    bool materialTiers = false;
    MaterialTier forcedMaterialTier = MaterialTier::Full;
    // ADR-138: a tier for procedural draws alone, or < 0 for "whatever the frame is using". The
    // frame-global tier measures a ceiling; this measures the share assignment could reach, because
    // on this content the assignable geometry is the scatter. Not a shipping setting -- an arm.
    int proceduralMaterialTier = -1;

    // ADR-155: the first LOD rung that shades at the flat tier, or < 0 for "no rung does". Rung
    // tracks projected size, so this demotes distant scatter and leaves the foreground alone --
    // measured at 5.64 ms for *every* procedural draw (ADR-138), of which this recovers the part
    // that is not in front of the camera. Explicit, general, and exposed through the tier table
    // rather than being a property of any one scene (§49).
    int flatTierFromRung = -1;

    // ADR-125 / §5.9: hysteresis makes the image depend on the camera's history, so an offline
    // render may not have it -- two renders of the same frame must agree whatever route the camera
    // took to get there. That rule was expressed in the CPU representation selector and *not* in
    // the GPU cull ladder, which read the scene's authored `lodHysteresis` at every tier; ADR-146
    // measured 30 of 582 instances landing on a different rung by approach at QualityTier::Offline.
    // Expressed here as policy so both paths read one field rather than each remembering the rule.
    bool lodHysteresisAllowed = true;
    // How many *local* (clustered) lights a fragment of each tier evaluates. Directional lights are
    // never capped: there are at most three of them, they reach every fragment, and dropping one is
    // a lighting change rather than a cost reduction. `kUnlimitedLocalLights` is the Full tier's
    // value and means "whatever the froxel holds".
    static constexpr std::uint32_t kUnlimitedLocalLights = 0xffffffffu;
    std::uint32_t reducedTierLocalLights = 6;
    std::uint32_t flatTierLocalLights = 2;

    // ---- §34 fixed render scale ------------------------------------------------------------------
    //
    // The fraction of the requested output resolution the scene is rendered at, resolved once when
    // the targets are sized. Fixed per tier and never adaptive: dynamic resolution is deferred with
    // its evidence (§5.8), and the evidence is that this renderer's scene pass is only 44%
    // resolution-dependent -- 640x400 is 0.26x the pixels of 1280x800 and 0.66x the scene time --
    // so the naive model that makes dynamic resolution attractive is wrong here by a factor of two.
    float renderScale = 1.0f;
    // ADR-1607: how a scene target smaller than the output (renderScale < 1) is brought up to it: the spatial upscaler
    // (a bicubic reconstruction clamped against ringing, then contrast-adaptive sharpening) or, off, the bilinear
    // fetch. Nothing changes at renderScale 1. The sharpening is the scene's look, not the tier's:
    // `post/output/upscale-sharpness` (ADR-1613).
    bool spatialUpscaler = true;

    // ---- ADR-1024: live edge antialiasing ----------------------------------------------------------
    //
    // The least FXAA (ADR-059, `post/output/antialias`) the frame gets, whatever the scene authored:
    // the pass runs at `max(authored, floor)`. A scene that asks for more still gets more. 0 -- every
    // tier's value, and the only value the Offline tier may hold -- leaves the frame exactly as
    // authored, so a render is unchanged by construction. The live editor raises it from the
    // person's "Live anti-aliasing" setting; nothing else does.
    //
    // A floor and not a tier default, because the evidence is that the live picture's jaggies are
    // not the tier's (docs/prototypes/sonic-garden/AA-RESEARCH.md: at matched resolution the
    // Realtime and Offline tiers are 0.6% apart on edge error) but the adaptive render scale's and
    // the missing antialiasing's; and a tier default would move every GPU test that renders at the
    // default tier.
    float antialiasFloor = 0.0f;

    // ADR-1083: the live quality ladder's gates on two of the scene's own post effects. They are
    // permissions, not settings: on, the scene's `post.motionBlurAmount` and `post.dofEnabled` run
    // exactly as authored; off, the frame skips that pass whatever the scene says. Like
    // `antialiasFloor` they exist for the live editor only -- every tier leaves them on, and an
    // offline render is asserted to (QualityPolicy::assertOfflineIsUncompromised).
    bool motionBlur = true;
    bool depthOfField = true;

    // ---- ADR-1094..1098: the live scalability levers (docs/live-optimizer/02-plan.md, Stage 2) ----
    //
    // Each is neutral at its default, so every tier -- and above all Offline (`assertOfflineIsUncompromised`) -- renders
    // exactly as before. Live levels and the named profiles (app/interactive_resolution.hpp) lower them. Heroes and
    // nodes marked "hero" are exempt from all of them (ADR-1097).
    //
    // Multiplies the LOD switch distances' denominator: 2 = every object reaches its next LOD at half the distance (or
    // twice the projected size). Entity mesh LOD chains and procedural LodSettings both read it.
    float lodBias = 1.0f;
    // Multiplies authored draw distances: procedural `maxDistance` and entity / rig cull distances. 1 = as authored.
    float drawDistanceScale = 1.0f;
    // A non-hero shadow caster whose bounding sphere projects to fewer pixels than this (on the camera's view) casts no
    // shadow. 0 = every caster in the shadow views casts.
    float shadowCasterMinPixels = 0.0f;
    // The gather effects' sample budget: motion blur's taps along the smear and depth of field's cap on its spiral taps
    // (192 at 1) are scaled by it. 0.5 = half the taps. 1 = as authored. (Half-RESOLUTION depth of field and motion
    // blur would need a CoC-aware composite with the full-resolution frame -- a shader algorithm change, out of this
    // stream's scope -- so the lever is the taps; see ADR-1094.)
    float postEffectQuality = 1.0f;
    // Particle emitters farther than this from the camera (metres) are neither simulated nor drawn. 0 = no limit.
    float particleCullDistance = 0.0f;
    // Diagnostic arm only (ADR-1098): material programs bypassed, every program-driven material drawn as its base
    // material, so a profile can MEASURE what the programs cost. No tier or level sets it.
    bool materialProgramsOff = false;
    // Diagnostic arm only (ADR-1812): compiled material programs not drawn even where a variant is ready -- every lit
    // path draws the interpreter -- so an A/B can measure what compiling buys in one process. No tier or level sets it.
    bool materialProgramsInterpreted = false;
    // Diagnostic arm only (ADR-1813): GTAO rebuilds its normals from depth differences, as before ADR-1813, and the
    // depth prepass writes no normals (one depth-only pass). No tier or level sets it.
    bool aoDepthNormals = false;
    // Diagnostic arm only (ADR-1815): the entity lit pass draws the general shader (every LIT_* feature compiled in)
    // even where a specialised variant is ready -- what specialisation buys, measured in one process.
    bool litGeneral = false;
    // ADR-1818: multiple-scattering energy compensation on every specular lobe (rough metals keep the energy a
    // single-scattering BRDF loses). On in every tier; off is the `nomultiscatter` arm, the picture before ADR-1818.
    bool multiScatter = true;
    // ADR-1820: glossy screen-space reflections on the opaque entities of a scene that opts in
    // (`environment.glossyReflections`). Kept at Ultra and High; off at Medium, Low, Emergency and the preview tier.
    bool glossySsr = true;
    // ADR-1222: the Astral Forge's tier (rendering::AstralRenderer). 0 = offline: every particle, the full-resolution
    // march, and a seek re-simulated from the song's start (exact); 1 = the live reference (the prototype's picture);
    // 2..4 = the live ladder's rungs, each simulating fewer particles (70%, 50%, 33%) with fewer god-ray taps, and no
    // shards from 3. A floor: higher is cheaper. The art direction never changes with it, only its sampling.
    std::uint32_t astralTier = 1;
    // ADR-1603: the refraction phase (refractive procedural surfaces read the refraction copy). Off, they draw as their
    // opaque material. The live ladder turns it off at Low and Emergency.
    bool refraction = true;
    // ADR-1640: a refractive material's chromatic dispersion (seven spectral reads of the copy along its offset). Off, every
    // refractive surface takes the single read. The live ladder turns it off from Medium; offline it is always on.
    bool refractionDispersion = true;
    // ADR-1603: the cinematic water's screen-space reflection (ADR-1286), as a fraction of its authored `ssrSteps` and
    // `reflectionRays` (at least one each); 0 turns the SSR off (the environment reflection alone). 1 = as authored.
    float waterSsrScale = 1.0f;
    // ADR-2022: whether a water surface's `reflectBlended` may draw the blended meshes into the frame copy. No tier
    // turns it off; it exists so `--ab nowaterblend` can measure the extra pass interleaved against itself.
    bool waterBlendedReflection = true;
    // ADR-3183: whether a water surface's `whitewater` is drawn (the wake probes and the froth). No tier turns it off; it
    // exists so `--ab nowhitewater` can measure its cost interleaved against itself.
    bool waterWhitewater = true;
    // ADR-1651: the aurora ribbons' planes (ADR-1641 `ribbonSteps`), as a fraction of the authored count (never under
    // the march's own floor of 8). 1 = as authored; nothing else reads it, so a scene with no ribbons is unchanged.
    float auroraStepScale = 1.0f;
    // ADR-2134: the cloud Environment's march (ADR-2100), which read only the scene and so cost the same at every live
    // level (Neon Dreams: ~180 ms of a 5K Emergency frame). Multipliers on what the clouds block authored, applied in
    // `cloudMarchQuality`: the march's resolution (a fraction of the authored `resolution`), its view steps (at least
    // 8; the v2 march's step growth widened so the rays still reach as far), its light taps (at least 1 where any
    // were authored), and a ceiling on its erosion octaves. Each is neutral at its default and no tier moves it: only
    // the live ladder lowers them, so a render (and `assertOfflineIsUncompromised`) is exactly as before.
    float cloudResolutionScale = 1.0f;
    float cloudStepScale = 1.0f;
    float cloudLightStepScale = 1.0f;
    std::uint32_t cloudErosionOctaves = 3;
    // ADR-2380: the cloud march amortised -- a quarter of the march's pixels (half its resolution on each axis), and no
    // march at all while nothing it depends on has changed (a parked, frozen frame re-composites the cached result).
    // Set by Draft's clouds Reduced and by the live ladder's Low and Emergency rungs; never by a render's tier, so a
    // Full or offline frame is untouched.
    bool cloudAmortize = false;
    // ADR-2421: the procedural city in Draft -- the kit's meshes drawn at a simplified level chosen on the CPU from the
    // distance, and whole objects the camera or a shadow view cannot reach not drawn at all. Set by Draft's city
    // Reduced and by the live ladder's Low and Emergency rungs; never by a render's tier, so a Full or offline frame is
    // untouched.
    bool cityDraft = false;

    // The local-light budget of one tier. One place, so the shader's table and the CPU's cannot
    // drift apart.
    [[nodiscard]] std::uint32_t localLightBudget(MaterialTier tier) const {
        switch (tier) {
        case MaterialTier::Full: return kUnlimitedLocalLights;
        case MaterialTier::ReducedLights: return reducedTierLocalLights;
        case MaterialTier::Flat: return flatTierLocalLights;
        }
        return kUnlimitedLocalLights;
    }

    [[nodiscard]] static QualitySettings forTier(QualityTier tier) {
        QualitySettings q;
        switch (tier) {
        case QualityTier::Preview:
            q.shadowResolution = 1024;
            q.cascadeCount = 3; // ADR-3376: two left small shadows to sharpen in as the camera came nearer
            q.shadowPcfTaps = 6;
            q.pcssBlockerTaps = 6;
            q.softShadows = false;
            q.contactSteps = 8;
            q.contactShadows = false; // ADR-1816: the preview tier skips the contact march
            q.parallaxSteps = 0;      // ADR-3147: and the parallax march (height maps draw flat, with their normal map)
            q.parallaxShadowSteps = 0;
            q.reliefSteps = 0;        // ADR-3150: a terrain's height maps still blend rock into ground; nothing is marched
            q.reliefShadowSteps = 0;
            q.glossySsr = false;      // ADR-1820
            q.aoSlices = 2;
            q.aoStepsPerSlice = 4;
            q.aoHistoryFrames = 6;
            q.sdfShadowSteps = 16;
            q.materialTiers = true;
            q.reducedTierLocalLights = 4;
            q.flatTierLocalLights = 1;
            q.flatTierFromRung = 1; // ADR-155
            q.volumeResolutionScale = 0.25f;
            q.temporalHistoryScale = 0.25f;
            q.postEffectTapScale = 0.5f; // ADR-1065
            q.volumeStepScale = 0.5f;
            q.volumeSpecialised = true;
            q.cosmicOctaveScale = 0.75f; // 4 nebula octaves -> 3
            q.cosmicSampleScale = 0.34f; // 3x3 planet cells -> 1x1, and the dust off
            q.cosmicNebulaScale = 0.25f; // the nebulae at a quarter of each axis
            // A quarter of the particles. Deliberately not zero: the Tree of Life's motes take 30
            // to 50 seconds of playback to reach the vortex (ADR-380), so a tier that cut them
            // hard would make a working effect look broken to anyone previewing it.
            q.particleSpawnScale = 0.25f;
            q.volumetricLightTile = 24.0f; // ADR-2213: 80x45x32 at 1080p, one sample a froxel
            q.volumetricLightSlices = 32;
            q.volumetricLightSubsamples = 1;
            q.volumetricLightLocalLights = 4;
            break;
        case QualityTier::Realtime:
            q.volumeSpecialised = true; // ADR-3383
            // ADR-450: the nebulae at a quarter of each axis. Measured against a control in which
            // they paint 81% of the frame, quarter moves 0.83% of it -- 0.007% of pixels by more
            // than two levels -- so this is a resolution the eye cannot find and the clock can.
            q.cosmicNebulaScale = 0.25f;
            q.materialTiers = true;
            // ADR-155: procedural draws below the foreground rung shade flat. Measured at +1.11 ms
            // (7.46%) on Glowmere with 3.07% of pixels differing and no visible change at full
            // size -- against 39.47% and an obviously flattened scene for demoting every rung.
            q.flatTierFromRung = 1;
            break;
        case QualityTier::High:
            q.shadowMaskScale = 1.0f; // the reference live picture: the term at full resolution
            q.closeCasterShadows = false; // ADR-3376
            q.shadowResolution = 2048;
            q.cascadeCount = 4;
            q.shadowPcfTaps = 20;
            q.pcssBlockerTaps = 16;
            q.contactSteps = 16;
            q.parallaxSteps = 24; // ADR-3147
            q.parallaxShadowSteps = 12;
            q.reliefSteps = 12; // ADR-3150
            q.reliefShadowSteps = 4;
            q.aoSlices = 4;
            q.aoStepsPerSlice = 8;
            q.aoHistoryFrames = 12;
            q.sdfShadowSteps = 32;
            // High keeps assignment on but only ever reaches the middle rung: the flat rung is a
            // visible reduction and High is the reference *live* picture. ADR-155: and it demotes
            // no LOD rung, for the same reason.
            q.materialTiers = true;
            q.reducedTierLocalLights = 12;
            q.flatTierLocalLights = 12;
            // The reference live picture, for the same reason `shadowMaskScale` is 1.0 here: the
            // tier exists to say what the frame looks like with no auxiliary pass downsampled.
            q.temporalHistoryScale = 0.5f;
            q.volumeResolutionScale = 1.0f;
            q.volumeSpecialised = true;
            q.cosmicOctaveScale = 1.25f; // 4 nebula octaves -> 5
            q.volumetricLightTile = 8.0f; // ADR-2213: 240x135x128 at 1080p
            q.volumetricLightSlices = 128;
            q.volumetricLightLocalLights = 16;
            break;
        case QualityTier::Offline:
            q.astralTier = 0; // ADR-1222
            q.shadowResolution = 4096;
            q.cascadeCount = 4;
            q.shadowPcfTaps = 24;
            q.pcssBlockerTaps = 24;
            q.contactSteps = 24;
            q.parallaxSteps = 48; // ADR-3147
            q.parallaxShadowSteps = 24;
            q.reliefSteps = 24; // ADR-3150
            q.reliefShadowSteps = 12;
            q.aoSlices = 6;
            q.aoStepsPerSlice = 12;
            q.aoResolutionScale = 1.0f;
            q.shadowMaskScale = 1.0f;
            q.aoHistoryFrames = 16;
            q.sdfShadowSteps = 48;
            q.sdfShadowScale = 1; // ADR-1165: the offline picture marches every texel
            q.cosmicOctaveScale = 1.5f;  // 4 nebula octaves -> 6
            q.cosmicSampleScale = 1.67f; // 3x3 planet and dust cells -> 5x5
            // §5.9: offline takes no representation or shading shortcut, and says so as data.
            q.materialTiers = false;
            q.forcedMaterialTier = MaterialTier::Full;
            q.renderScale = 1.0f;
            // §5.9: an offline render takes no temporal or resolution shortcut. The march runs
            // per pixel at the authored step count, and the composite is then an exact copy.
            // §5.9: offline takes no temporal shortcut -- the ring is full resolution, so an
            // offline echo is the preview's echo without its downsample.
            q.temporalHistoryScale = 1.0f;
            q.volumeResolutionScale = 1.0f;
            q.volumeStepScale = 1.0f;
            // ADR-919: and it raises what a scene authored below the offline floors. 32 steps is
            // where ADR-577 measured the march's animated grain fall from 1% of the medium's
            // brightness (16 steps) to 1e-4; 16x is the anisotropy WebGPU's samplers allow; 1024
            // a face spans a texel of the visible sky over about 5 px of a 2160-line frame at a
            // 40 degree lens, where the default 128 spanned 38.
            q.volumeStepFloor = 32;
            q.textureAnisotropy = 16;
            q.skyCubeFloor = 1024;
            // §5.9 / ADR-146: and it carries no history in the LOD ladder either, so the frame
            // does not depend on which way the camera arrived at it.
            q.lodHysteresisAllowed = false;
            q.volumetricLightTile = 8.0f; // ADR-2213: High's grid, four samples a froxel
            q.volumetricLightSlices = 128;
            q.volumetricLightSubsamples = 4;
            q.volumetricLightLocalLights = 32;
            break;
        }
        // ADR-3191: the placed volume's own shadow march, by tier (see `volumeShadowSteps`).
        q.volumeShadowSteps = volumeShadowStepsForTier(tier);
        q.volumeShadowedMax = tier == QualityTier::Offline ? 0u : 1u;
        return q;
    }
};

} // namespace avgen::rendering
