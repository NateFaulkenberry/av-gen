// Shared PBR fragment shading (ADR-023): included by pbr.wgsl (entities), procedural.wgsl
// (instanced procedural geometry) and sdf_raymarch.wgsl (raymarched surfaces) so every path
// shades identically. Expects `frame` and `object` from common.wgsl; declares the material
// (group 2) and IBL (group 3) bindings.
//
// glTF metallic-roughness PBR: Cook-Torrance (GGX distribution, height-correlated Smith
// visibility, Schlick Fresnel) for punctual lights, split-sum image-based lighting, normal
// mapping via a derivative-based cotangent frame, emissive, occlusion, alpha mask/blend, then
// distance fog. Outputs scene-linear HDR radiance; tone mapping happens in tonemap.wgsl.
//
// Procedural materials (ADR-030, layered in ADR-036; material.wgsl): when the bound material names a program
// (materialSelect.program >= 0, a slot in materialPrograms) the program runs first, before any
// texture or lighting, and replaces the object's base colour, metallic, roughness, emission and
// opacity; the per-instance multipliers and the material textures then apply to its result. With
// no program the path is byte for byte the pre-ADR-030 shader. Modules that include this file
// must also include fields.wgsl (material.wgsl needs it for Field ops).
//
// Lighting (ADR-033/034) lives in lighting.wgsl: the packed light buffer, the froxel grid, area
// lights, shadow maps, contact shadows and ambient occlusion. Every path through this file uses
// it, so a mesh, an instance and an SDF surface receive light identically.
#include "material.wgsl"
#include "lighting.wgsl"
// ADR-207. Included here, so the one file every shading path goes through is also the one
// place surface waves are applied: entities, skinned characters, the procedural scatter and
// raymarched SDF surfaces all receive a wave with no per-asset code. It reads `kProceduralDraw`,
// which every includer of this file already defines.
#include "wave_effects.wgsl"
// ADR-230 §6. Only the ground half: the comet marching and the aurora shells belong to the sky
// draw, and a surface fragment has no use for them.
#include "atmosphere_ground.wgsl"
// ADR-1151: the reflection-only bands, read from the frame block (the particle path supplies its own).
// ADR-1815: lit-shader specialisation (see lighting.wgsl for the light-loop gates). `true` in the general shader.
// ADR-1819: set only by the entity refraction pipeline (`fs_main_refract`, an imported glass drawn after the refraction
// copy): the diffuse is scaled by 1 - its KHR_materials_transmission factor (object.refraction1.w), because the light it
// transmits replaces its diffuse, as glTF defines. `false` everywhere else, where the code below is compiled out and
// the shading is the shader before ADR-1819 exactly; so is an imported glass's opaque fallback.
override LIT_TRANSMISSION: bool = false;
// ADR-1820: set only by the glossy-SSR pipeline (`fs_main_ssr`, the SSR-eligible entities drawn again after the
// refraction copy). The surface is shaded as usual up to its environment reflection, skipping the direct lights, and
// what the SSR needs is left in `ssrSurface` for the entry point, which adds the reflection's difference. `false`
// everywhere else: the code below is compiled out and the shading is the shader before ADR-1820 exactly.
override LIT_SSR: bool = false;
struct SsrSurface {
    normal: vec3<f32>,     // the shading normal (normal map and all)
    dir: vec3<f32>,        // the reflection direction the environment was read along
    roughness: f32,
    weight: vec3<f32>,     // what multiplies the reflected radiance: split-sum DFG x specular occlusion x ADR-1818 x AO
    environment: vec3<f32>, // the environment reflection the lit pass added (prefiltered x weight x IBL intensity)
};
var<private> ssrSurface: SsrSurface;

override LIT_PROGRAMS: bool = true;     // ADR-030 material programs (a draw with `materialSelect.program >= 0`)
override LIT_FX: bool = true;           // ADR-703 entity effect lanes (`fxA.z != 0`)
override LIT_OPTICS: bool = true;       // ADR-1143 anisotropy and thin film; ADR-1149/1152 surface detail
override LIT_BANDS: bool = true;        // ADR-1151 reflection bands
override LIT_WAVES: bool = true;        // ADR-207 surface waves
override LIT_ATMOS_GROUND: bool = true; // ADR-230 sky-effect ground illumination

fn litWavesAt(worldPos: vec3<f32>, normal: vec3<f32>, emission: vec3<f32>) -> WaveResult {
    if (LIT_WAVES) {
        return wavesAt(worldPos, normal, emission);
    }
    var none: WaveResult;
    return none;
}

fn litAtmosphereGroundAt(worldPos: vec3<f32>, normal: vec3<f32>) -> vec3<f32> {
    if (LIT_ATMOS_GROUND) {
        return atmosphereGroundAt(worldPos, normal);
    }
    return vec3<f32>(0.0);
}

fn bandLaneInfo() -> vec4<f32> { return frame.bandsInfo; }
fn bandLaneSoft() -> vec4<f32> { return frame.bandsSoft; }
fn bandLaneSoft2() -> vec4<f32> { return frame.bandsSoft2; }
fn bandLaneRate() -> vec4<f32> { return frame.bandsRate; }
fn bandLane(i: u32) -> vec4<f32> { return frame.bands[i]; }
#include "reflection_bands.wgsl"

// ADR-1152: what a surface's authored micro-geometry (the guilloche engraving) tells the shading beyond its
// normal, which the caller has already perturbed. Every includer of this file defines
// `fn surfaceDetail() -> SurfaceDetail`; all but the engraved SDF variant return the zero record, a
// constant, so the branches on it below compile away -- the ADR-138 pattern, so a missing definition is a
// compile error rather than a silently ignored engraving.
struct SurfaceDetail {
    tangent: vec3<f32>, // the line direction (unit), or 0: the anisotropy keeps ADR-1143's reference axis
    groove: f32,        // 0..1: how much of a groove the pixel sees; widens a band's reflection across it
    across: vec3<f32>,  // the direction across the grooves (unit, in the tangent plane)
    grating: f32,       // the grooves' diffraction strength (0 = none)
    spacing: f32,       // the grating's line spacing in nm (the first order's dispersion)
    film: f32,          // ADR-1149: nm of temper film added here (regions near authored features, and its noise)
    polish: f32,        // ADR-1149: 0..1, how much of the roughness the regions polish away here
};

// ---- ADR-703: per-entity effect lanes (FXL) ------------------------------------------------------
//
// Glow, Pulse and Bloom Source reach a surface through these (world/effects/entity_fx.hpp). They are
// a module-scope PRIVATE variable rather than a read of the `entityFx` buffer because only pbr.wgsl
// and procedural.wgsl bind that buffer, each at its own group-1 binding (sdf_raymarch.wgsl binds
// none), and a function here that named a binding would put it in every includer's pipeline. Each
// binding includer fills this through `setEntityFxLanes` before calling `shadeSurface`; an includer
// that does not leaves it zero, which is the gate's "off".
struct EntityFxLanes {
    a: vec4<f32>,        // object.fxA: x = gain, y = bloom share, z = flags, w = record index
    b: vec4<f32>,        // object.fxB: rgb = tint on the material's own emission
    add: vec4<f32>,      // record lane 2: rgb = added radiance
    rim: vec4<f32>,      // record lane 3: rgb = rim radiance at grazing, w = rim power
    bandAxis: vec4<f32>, // record lane 4: u = dot(p, xyz) + w runs 0..1 across the owner
    band: vec4<f32>,     // record lane 5: x = centre, y = half width, z = waveform, w = depth
    // Wave 2 (world::EntityFxLaneIndex 6..14): the owner frame and the clip.
    frame0: vec4<f32>,   // lanes 6..8: world -> owner space q (rows)
    frame1: vec4<f32>,
    frame2: vec4<f32>,
    shape: vec4<f32>,    // lane 9: xyz = the node's origin in q, w = gy (h = q.y * gy + 0.5)
    clip: vec4<f32>,     // lane 10: x = mode, y = threshold, z = edge width, w = noise scale
    clipEdge: vec4<f32>, // lane 11: rgb = edge radiance, w = breakup / direction bias
    travel: vec4<f32>,   // lane 14 (only .w is read here: 1 / the largest radial distance)
};
var<private> entityFxLanes: EntityFxLanes;
// Set by `shadeSurface` when the clip removes this fragment. The DISCARD is the includer's, at the
// very end of its fragment entry, after every derivative and implicit-derivative sample: a discard
// in non-uniform control flow ahead of them left the surviving neighbours of a quad reading
// undefined derivatives on Metal, and one NaN from that blew the whole frame's exposure out (found
// by the dissolve shadow test, whose frame went black). Only the includers that fill the lanes
// (pbr.wgsl, procedural.wgsl) read it; for any other it stays false.
var<private> fxClipDiscard: bool;
// ADR-1996: the material program's opacity output at this fragment (1 without a program). The refraction phase scales
// the material's refraction opacity by it, so a program thins a surface per pixel.
var<private> shadeOpacity: f32 = 1.0;

// The extension record (world::EntityFxExtLane), read only when `kFxExt` is set.
struct EntityFxExtLanes {
    bio0: vec4<f32>,   // x = pattern, y = scale, z = coverage, w = colour variation
    bio1: vec4<f32>,   // rgb = radiance, w = breathe rate (Hz)
    bio2: vec4<f32>,   // x = breathe depth, y = wave speed, z = wave interval (s), w = wave gain
    veins0: vec4<f32>, // x = scale, y = width, z = noise, w = coordinate (0 height, 1 radial)
    veins1: vec4<f32>, // rgb = near radiance, w = pulse speed
    veins2: vec4<f32>, // rgb = far radiance, w = pulse width
    veins3: vec4<f32>, // x = pulse interval, y = glow between pulses
    hue0: vec4<f32>,   // x = speed, y = range, z = spatial frequency, w = channel
    hue1: vec4<f32>,   // xyz = axis (q), w = phase
    rim0: vec4<f32>,   // rgb = radiance, w = power
    rim1: vec4<f32>,   // xyz = direction (view space), w = threshold
    rim2: vec4<f32>,   // x = softness
};
var<private> entityFxExt: EntityFxExtLanes;

// The flag bits of `fxA.z` (world::EntityFxFlag).
const FX_RECORD: u32 = 2u;
const FX_BAND: u32 = 4u;
const FX_BLOOM_SHARE: u32 = 8u;
const FX_CLIP: u32 = 16u;
const FX_INFLATE: u32 = 32u;
const FX_TRAVEL: u32 = 64u;
const FX_SMEAR: u32 = 128u;
const FX_EXT: u32 = 256u;
const FX_BIO: u32 = 512u;
const FX_VEINS: u32 = 1024u;
const FX_HUE: u32 = 2048u;
const FX_RIM_LIGHT: u32 = 4096u;
const FX_DISPLACE: u32 = 224u; // FX_INFLATE | FX_TRAVEL | FX_SMEAR

// Fills the lanes from a draw's inline pair and its record. Called by each includer that binds the
// record buffer (pbr.wgsl for entities and skinned characters, procedural.wgsl for procedural
// objects) behind its own `fxA.z != 0` gate, so there is one reading of the record, not one per path.
fn setEntityFxLanes(a: vec4<f32>, b: vec4<f32>, record: EntityFx) {
    entityFxLanes.a = a;
    entityFxLanes.b = b;
    entityFxLanes.add = record.lanes[2];
    entityFxLanes.rim = record.lanes[3];
    entityFxLanes.bandAxis = record.lanes[4];
    entityFxLanes.band = record.lanes[5];
    entityFxLanes.frame0 = record.lanes[6];
    entityFxLanes.frame1 = record.lanes[7];
    entityFxLanes.frame2 = record.lanes[8];
    entityFxLanes.shape = record.lanes[9];
    entityFxLanes.clip = record.lanes[10];
    entityFxLanes.clipEdge = record.lanes[11];
    entityFxLanes.travel = record.lanes[14];
}

// The extension record (index + 1), by the same includers, only when the flags carry FX_EXT.
fn setEntityFxExt(record: EntityFx) {
    entityFxExt.bio0 = record.lanes[0];
    entityFxExt.bio1 = record.lanes[1];
    entityFxExt.bio2 = record.lanes[2];
    entityFxExt.veins0 = record.lanes[3];
    entityFxExt.veins1 = record.lanes[4];
    entityFxExt.veins2 = record.lanes[5];
    entityFxExt.veins3 = record.lanes[6];
    entityFxExt.hue0 = record.lanes[7];
    entityFxExt.hue1 = record.lanes[8];
    entityFxExt.rim0 = record.lanes[9];
    entityFxExt.rim1 = record.lanes[10];
    entityFxExt.rim2 = record.lanes[11];
}

// ---- Wave 2: the owner frame, the vertex sub-blocks and the clip ---------------------------------
//
// Everything below is reached only through a flag bit, so a draw whose flags do not carry it -- and
// every draw with `fxA.z == 0` -- runs none of it. The vertex half is called from each includer's
// vertex stage (pbr.wgsl `vs_entity`, procedural.wgsl `vs_proc`) for the current AND the previous
// frame's time, so the velocity target sees the motion; the clip half from the lit fragment AND the
// depth-only fragment, so the depth prepass and every shadow map lose exactly what the colour does.

// A world point in its owner's space q: node-local, centred on the drawn bounds, divided by their
// half diagonal (about [-1, 1]), so a pattern or a front rides the owner however it moves.
fn fxOwnerSpace(p: vec3<f32>, f0: vec4<f32>, f1: vec4<f32>, f2: vec4<f32>) -> vec3<f32> {
    let h = vec4<f32>(p, 1.0);
    return vec3<f32>(dot(f0, h), dot(f1, h), dot(f2, h));
}

// The record lanes the vertex stage reads (world::EntityFxLaneIndex 6..9 and 12..15).
struct FxVertexLanes {
    frame0: vec4<f32>,
    frame1: vec4<f32>,
    frame2: vec4<f32>,
    shape: vec4<f32>,
    inflate: vec4<f32>, // x = amplitude (m), y = rate (Hz), z = asymmetry, w = phase
    region: vec4<f32>,  // x = region centre (h), y = region width, z = bulge amplitude, w = bulge width
    travel: vec4<f32>,  // x = speed (h/s), y = interval (h), z = direction, w = radial
    smear: vec4<f32>,   // xyz = smear vector (m), w = sharpness
};

fn fxVertexLanesOf(record: EntityFx) -> FxVertexLanes {
    var l: FxVertexLanes;
    l.frame0 = record.lanes[6];
    l.frame1 = record.lanes[7];
    l.frame2 = record.lanes[8];
    l.shape = record.lanes[9];
    l.inflate = record.lanes[12];
    l.region = record.lanes[13];
    l.travel = record.lanes[14];
    l.smear = record.lanes[15];
    return l;
}

// One breath, x in cycles: 0 -> 1 -> 0, the swell taking `a` of the cycle and the fall the rest.
// Asymmetry > 0 is a quick inhale and a long exhale.
fn fxBreath(x: f32, asymmetry: f32) -> f32 {
    let a = clamp(0.5 - 0.4 * asymmetry, 0.1, 0.9);
    let u = fract(x);
    if (u < a) {
        return smoothstep(0.0, 1.0, u / a);
    }
    return 1.0 - smoothstep(0.0, 1.0, (u - a) / (1.0 - a));
}

// Where the displacement sub-blocks move a vertex at world position `p` with world normal `n`, at
// transport second `t`. The modes SUM (rendering-architecture §7): a Breathing, an Organic Pulsation
// and a Motion Smear on one owner all move it. Only the vertex's position is displaced; the normal is
// the undisplaced one (a swell of a few centimetres does not need a new normal).
fn fxVertexOffset(p: vec3<f32>, n: vec3<f32>, t: f32, flags: u32, l: FxVertexLanes) -> vec3<f32> {
    var off = vec3<f32>(0.0);
    if ((flags & (FX_INFLATE | FX_TRAVEL)) != 0u) {
        let q = fxOwnerSpace(p, l.frame0, l.frame1, l.frame2);
        let h = q.y * l.shape.w + 0.5;
        if ((flags & FX_INFLATE) != 0u) {
            var region = 1.0;
            if (l.region.y > 0.0) {
                let d = (h - l.region.x) / l.region.y;
                region = exp(-d * d);
            }
            off = off + n * (l.inflate.x * fxBreath(t * l.inflate.y + l.inflate.w, l.inflate.z) * region);
        }
        if ((flags & FX_TRAVEL) != 0u) {
            let s = select(1.0 - h, h, l.travel.z > 0.0);
            let interval = max(l.travel.y, 1e-3);
            let u = s - l.travel.x * t;
            let d = (fract(u / interval + 0.5) - 0.5) * interval;
            let w = max(l.region.w, 1e-3);
            off = off + n * (l.region.z * exp(-(d * d) / (w * w)));
        }
    }
    if ((flags & FX_SMEAR) != 0u) {
        let len = length(l.smear.xyz);
        let dir = l.smear.xyz / max(len, 1e-6);
        off = off + l.smear.xyz * pow(clamp(dot(n, dir), 0.0, 1.0), l.smear.w);
    }
    return off;
}

// The clip's keep-value at a world point: kept where k >= the threshold (lane 10.y), which the CPU
// chose so that "nothing hidden" keeps every k and draws no edge, and "all hidden" keeps none
// (world::entityFxClipThreshold). Noise: a dissolve, optionally swept by height (bias > 0 from the
// bottom up, < 0 from the top down). Height and Radial: a growth front, tip or rim first to go and
// last to come, with noise breaking the front up.
fn fxClipKeep(worldPos: vec3<f32>) -> f32 {
    let l = entityFxLanes;
    let q = fxOwnerSpace(worldPos, l.frame0, l.frame1, l.frame2);
    let mode = u32(l.clip.x + 0.5);
    let h = q.y * l.shape.w + 0.5;
    let breakup = l.clipEdge.w;
    let noise = fbm3(q * l.clip.w + vec3<f32>(3.7, 1.3, 5.1), 7u);
    if (mode == 1u) {
        let k = clamp((noise - 0.5) * 2.0 + 0.5, 0.0, 1.0);
        return select(mix(k, 1.0 - h, -breakup), mix(k, h, breakup), breakup >= 0.0);
    }
    var k = 1.0 - h;
    if (mode == 3u) {
        k = 1.0 - length(q - l.shape.xyz) * l.travel.w;
    }
    return k + breakup * 0.5 * (noise - 0.5);
}

// True where the clip removes this fragment; the depth-only entries call this and discard.
fn fxClipped(worldPos: vec3<f32>) -> bool {
    return fxClipKeep(worldPos) < entityFxLanes.clip.y;
}

// The world size of one pixel at a view depth, stretched by grazing: how fine a pattern may get before
// it has to fade to its mean rather than alias. Derivative-free (the pattern branches are uniform per
// draw, but the analysis cannot see that through a private variable), from the projection's focal
// scale -- row 1 of viewProj is P11 times the camera's unit up axis.
fn fxFootprint(viewDepth: f32, nDotV: f32) -> f32 {
    let focal = length(vec3<f32>(frame.viewProj[0].y, frame.viewProj[1].y, frame.viewProj[2].y));
    return viewDepth * 2.0 / max(focal * frame.targetSize.y, 1e-4) / max(nDotV, 0.25);
}

// Hue rotation about the grey axis (Rodrigues), `turns` of the wheel; luminance is nearly kept.
fn fxHueRotate(c: vec3<f32>, turns: f32) -> vec3<f32> {
    let a = turns * 6.28318530718;
    let k = vec3<f32>(0.57735027);
    let cs = cos(a);
    return max(c * cs + cross(k, c) * sin(a) + k * dot(k, c) * (1.0 - cs), vec3<f32>(0.0));
}

// Color Cycling: how far the hue is turned here and now. A range of a whole turn or more runs round
// the wheel; less swings back and forth within it.
fn fxHueTurns(worldPos: vec3<f32>) -> f32 {
    let e = entityFxExt;
    let l = entityFxLanes;
    let q = fxOwnerSpace(worldPos, l.frame0, l.frame1, l.frame2);
    let phase = frame.params.x * e.hue0.x + dot(q, e.hue1.xyz) * e.hue0.z + e.hue1.w;
    if (e.hue0.y >= 1.0) {
        return phase;
    }
    return e.hue0.y * 0.5 * sin(6.28318530718 * phase);
}

// Bioluminescence: photophores, stripes or cell walls in owner space, each cell breathing on its own
// phase, with a slow wave rolling up the body now and then. Fades to its mean coverage where a cell
// is smaller than about a pixel, so a distant creature glows evenly instead of sparkling.
fn fxBioAt(worldPos: vec3<f32>, viewDepth: f32, nDotV: f32) -> vec3<f32> {
    let e = entityFxExt;
    let l = entityFxLanes;
    let q = fxOwnerSpace(worldPos, l.frame0, l.frame1, l.frame2);
    let scale = e.bio0.y;
    let p = q * scale;
    let cov = clamp(e.bio0.z, 0.0, 1.0);
    let foot = fxFootprint(viewDepth, nDotV) * length(l.frame0.xyz) * scale; // pixels, in cells
    let soft = max(0.04, foot);
    let pattern = u32(e.bio0.x + 0.5);
    var mask = 0.0;
    var cell = 0.0;
    var mean = 0.0;
    if (pattern == 2u) { // stripes, wavering round the body
        let s = q.y * scale + 0.6 * (fbm3(p * 0.5, 13u) - 0.5);
        let f = fract(s) - 0.5;
        let halfWidth = mix(0.06, 0.4, cov);
        mask = 1.0 - smoothstep(halfWidth - soft, halfWidth + soft, abs(f));
        cell = hash01(vec3<i32>(i32(floor(s)), 0, 0), 17u);
        mean = 2.0 * halfWidth;
    } else {
        let w = worleyF1F2(p, 11u);
        cell = w.z;
        if (pattern == 3u) { // cell walls
            let width = mix(0.03, 0.22, cov);
            mask = 1.0 - smoothstep(width - soft, width + soft, w.y - w.x);
            mean = 2.5 * width;
        } else { // spots
            let r0 = mix(0.12, 0.45, cov);
            mask = 1.0 - smoothstep(r0 - soft, r0 + soft, w.x);
            mean = 2.0 * r0 * r0;
        }
    }
    mask = mix(mask, clamp(mean, 0.0, 1.0), smoothstep(0.35, 1.2, foot));
    let t = frame.params.x;
    // Asynchronous breathing: every cell on its own phase.
    let breathe = 1.0 - e.bio2.x * (0.5 + 0.5 * sin(6.28318530718 * (t * e.bio1.w + cell)));
    // The wave: once every `interval` seconds a band rolls from the bottom of the body to the top.
    let h = q.y * l.shape.w + 0.5;
    let front = (t - floor(t / e.bio2.z) * e.bio2.z) * e.bio2.y - 0.2;
    let dw = (h - front) / 0.12;
    let wave = e.bio2.w * exp(-dw * dw);
    let color = fxHueRotate(e.bio1.rgb, (cell - 0.5) * e.bio0.w);
    return color * mask * (breathe + wave);
}

// Pulsing Veins: the edges of a domain-warped Worley field (F2 - F1 small) as a vein network,
// thinning away from the source, with pulses of light travelling outward along it.
fn fxVeinsAt(worldPos: vec3<f32>, viewDepth: f32, nDotV: f32) -> vec3<f32> {
    let e = entityFxExt;
    let l = entityFxLanes;
    let q = fxOwnerSpace(worldPos, l.frame0, l.frame1, l.frame2);
    let scale = e.veins0.x;
    var p = q * scale;
    p = p + e.veins0.z * fbm3Vec(p * 0.45, 19u);
    let w = worleyF1F2(p, 23u);
    let c = select(q.y * l.shape.w + 0.5, length(q - l.shape.xyz) * l.travel.w, e.veins0.w > 0.5);
    let width = e.veins0.y * mix(1.0, 0.45, clamp(c, 0.0, 1.0));
    let foot = fxFootprint(viewDepth, nDotV) * length(l.frame0.xyz) * scale;
    let soft = max(width * 0.35, foot * 0.5);
    var mask = 1.0 - smoothstep(width - soft, width + soft, w.y - w.x);
    mask = mix(mask, clamp(width * 2.5, 0.0, 1.0), smoothstep(width * 2.0, width * 8.0, foot));
    let interval = max(e.veins3.x, 1e-3);
    let u = c - e.veins1.w * frame.params.x;
    let d = (fract(u / interval + 0.5) - 0.5) * interval;
    let pw = max(e.veins2.w, 1e-3);
    let pulse = exp(-(d * d) / (pw * pw));
    let intensity = e.veins3.y + (1.0 - e.veins3.y) * pulse;
    return mix(e.veins1.rgb, e.veins2.rgb, clamp(c, 0.0, 1.0)) * mask * intensity;
}

// Rim Light: a kicker. Grazing (1 - N.V)^power, but only on the side facing the rim direction, which
// is fixed in VIEW space so it frames the same way wherever the camera goes.
fn fxRimLightAt(n: vec3<f32>, v: vec3<f32>) -> vec3<f32> {
    let e = entityFxExt;
    let d = e.rim1.xyz;
    let dir = normalize(frame.cameraRight.xyz * d.x + frame.cameraUp.xyz * d.y + frame.cameraForward.xyz * d.z);
    let facing = pow(1.0 - clamp(dot(n, v), 0.0, 1.0), max(e.rim0.w, 0.05));
    let soft = max(e.rim2.x, 1e-3);
    let side = smoothstep(e.rim1.w - soft, e.rim1.w + soft, dot(n, dir));
    return e.rim0.rgb * facing * side;
}

// One cycle of a pulse waveform, x in [0, 1): 0 at both ends, 1 at the crest. The GPU twin of
// `world::pulseWave` (entity_fx.cpp); the numbering is `world::FxWaveform`'s and is append-only.
fn fxWave(kind: u32, xIn: f32) -> f32 {
    let x = fract(xIn);
    if (kind == 1u) { // triangle
        return 1.0 - abs(2.0 * x - 1.0);
    }
    if (kind == 2u) { // square, soft-edged, on for the middle half
        return smoothstep(0.22, 0.28, x) * (1.0 - smoothstep(0.72, 0.78, x));
    }
    if (kind == 3u) { // saw, falling away softly at the end
        return x * (1.0 - smoothstep(0.94, 1.0, x));
    }
    if (kind == 4u) { // heartbeat: lub-dub
        let a = (x - 0.15) / 0.045;
        let b = (x - 0.38) / 0.06;
        return min(1.0, exp(-a * a) + 0.6 * exp(-b * b));
    }
    return 0.5 - 0.5 * cos(6.28318530718 * x); // sine
}

// The travelling band's multiplier at a world position: 1 - depth outside the band, rising to 1 at
// its crest. The cross-section is one cycle of the pulse's waveform spread over the band's width.
fn fxBandAt(worldPos: vec3<f32>) -> f32 {
    let lanes = entityFxLanes;
    let u = dot(worldPos, lanes.bandAxis.xyz) + lanes.bandAxis.w;
    let x = (u - lanes.band.x) / max(2.0 * lanes.band.y, 1e-4) + 0.5;
    var w = 0.0;
    if (x > 0.0 && x < 1.0) {
        w = fxWave(u32(lanes.band.z + 0.5), x);
    }
    return 1.0 - lanes.band.w + lanes.band.w * w;
}

// Bloom Source: the emission target is raised `share` of the way towards the surface's whole
// (pre-fog) radiance, so selective bloom treats that much of it as light; the colour is untouched.
fn fxBloomShare(result: ShadeResult, radiance: vec3<f32>) -> ShadeResult {
    var out = result;
    let share = clamp(entityFxLanes.a.y, 0.0, 1.0);
    out.emission = out.emission + share * max(radiance - out.emission, vec3<f32>(0.0));
    out.bloomWeight = max(out.bloomWeight, share);
    return out;
}

// applyFog / fogHeightIntegral moved to common.wgsl in ADR-099: water.wgsl needs the same fog and
// does not include this file, and two copies of a fog curve is how two surfaces end up in
// different weather.

// Which program the bound material runs; a 16-byte slice of the shared select buffer.
struct MaterialSelect {
    program: i32,   // material program slot, -1 = none
    pad0: i32,
    pad1: i32,
    pad2: i32,
};

@group(2) @binding(0) var materialSampler: sampler;
@group(2) @binding(1) var baseColorTex: texture_2d<f32>;
@group(2) @binding(2) var metallicRoughnessTex: texture_2d<f32>;
@group(2) @binding(3) var normalTex: texture_2d<f32>;
@group(2) @binding(4) var emissiveTex: texture_2d<f32>;
@group(2) @binding(5) var occlusionTex: texture_2d<f32>;
@group(2) @binding(6) var<storage, read> materialPrograms: MaterialProgramBlock;
@group(2) @binding(7) var<uniform> materialSelect: MaterialSelect;
// ADR-1642: the images material programs' texture ops read (material.wgsl's matTextureOp), one scene-wide array per
// colour space, and a repeating trilinear sampler. A 1x1 layer when the scene names none.
@group(2) @binding(9) var programTexturesSrgb: texture_2d_array<f32>;
@group(2) @binding(10) var programTexturesLinear: texture_2d_array<f32>;
@group(2) @binding(11) var programTextureSampler: sampler;

@group(3) @binding(0) var iblSampler: sampler;
@group(3) @binding(1) var irradianceMap: texture_cube<f32>;
@group(3) @binding(2) var prefilteredMap: texture_cube<f32>;
@group(3) @binding(3) var brdfLut: texture_2d<f32>;

fn distributionGGX(nDotH: f32, alpha: f32) -> f32 {
    let a2 = alpha * alpha;
    let d = nDotH * nDotH * (a2 - 1.0) + 1.0;
    return a2 / (PI * d * d + 1e-7);
}

// Height-correlated Smith visibility term (Heitz 2014), already divided by 4 n.l n.v.
fn visibilitySmithGGX(nDotV: f32, nDotL: f32, alpha: f32) -> f32 {
    let a2 = alpha * alpha;
    let ggxV = nDotL * sqrt(nDotV * nDotV * (1.0 - a2) + a2);
    let ggxL = nDotV * sqrt(nDotL * nDotL * (1.0 - a2) + a2);
    return 0.5 / max(ggxV + ggxL, 1e-5);
}

fn fresnelSchlick(cosTheta: f32, f0: vec3<f32>) -> vec3<f32> {
    return f0 + (vec3<f32>(1.0) - f0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

fn fresnelSchlickRoughness(cosTheta: f32, f0: vec3<f32>, roughness: f32) -> vec3<f32> {
    let fr = max(vec3<f32>(1.0 - roughness), f0) - f0;
    return f0 + fr * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

// The cotangent frame a tangent-space normal is expressed in (Schüler), from screen-space
// derivatives, so meshes need no tangent attribute. It takes derivatives, so it must be called in
// uniform control flow; `perturbNormal` below is the whole operation for callers that can.
fn cotangentFrame(n: vec3<f32>, worldPos: vec3<f32>, uv: vec2<f32>) -> mat3x3<f32> {
    let dp1 = dpdx(worldPos);
    let dp2 = dpdy(worldPos);
    let duv1 = dpdx(uv);
    let duv2 = dpdy(uv);
    let dp2perp = cross(dp2, n);
    let dp1perp = cross(n, dp1);
    let t = dp2perp * duv1.x + dp1perp * duv2.x;
    let b = dp2perp * duv1.y + dp1perp * duv2.y;
    let scale = max(dot(t, t), dot(b, b));
    // Whether the UVs have a gradient here, judged against the gradients themselves and never against a fixed number.
    // `scale` is (metres per pixel x UV per pixel)^2, so it falls with the square of the pixel's footprint: a 2K stone
    // seen from two metres at 1080p is near 1e-12, and the old `scale < 1e-12` sent every pixel closer than that to the
    // fallback frame below, whose tangent has nothing to do with the map's. The normal map's light then turned at a
    // line of constant distance that swept the surface as the camera moved: the texture seemed to slide, and jumped
    // where the line crossed. Degenerate now means a UV gradient under the UVs' own float precision (a constant UV),
    // or a frame that is vanishing next to the gradients it was built from (UVs collapsed to a line).
    let uvSpan = dot(duv1, duv1) + dot(duv2, duv2);
    let uvFloor = 1e-6 * max(max(abs(uv.x), abs(uv.y)), 1.0);
    if (uvSpan <= uvFloor * uvFloor || scale <= 1e-8 * uvSpan * (dot(dp1, dp1) + dot(dp2, dp2))) {
        // No usable UV gradient (procedural geometry often carries a constant UV): fall back to a
        // frame built from the position gradient, so a program's normal channel still perturbs.
        let tf = matSafeNormalize(dp1 - n * dot(n, dp1), vec3<f32>(1.0, 0.0, 0.0));
        return mat3x3<f32>(tf, cross(n, tf), n);
    }
    // No epsilon added: next to a `scale` of 1e-12 it would shorten the frame, and the bumps with it, by distance.
    let invMax = inverseSqrt(scale);
    return mat3x3<f32>(t * invMax, b * invMax, n);
}

fn perturbNormal(n: vec3<f32>, worldPos: vec3<f32>, uv: vec2<f32>, mapNormal: vec3<f32>) -> vec3<f32> {
    return normalize(cotangentFrame(n, worldPos, uv) * mapNormal);
}

// ---- ADR-3147: parallax occlusion mapping ---------------------------------------------------------------------------
//
// A height map (white high, black low) describes relief below the mesh's surface, `object.height.x` metres deep at its
// black. Per pixel, the view ray is walked down into that relief until it meets it, and every map of the material is
// read there instead of where the ray met the flat mesh, so grooves hide behind ridges as the camera moves; then a second
// walk from that point toward each of the first two directional lights asks whether the relief shadows it. Nothing is
// carried between frames and nothing depends on the frame number, so a frame reached by seeking is the frame reached by
// playing. The written depth and the velocity are the mesh's: the surface does not move, only where its maps are read.
//
// Metres, not a unitless scale: the surface's UV gradients (world vector -> change of u and of v) are worked out per pixel
// from the screen derivatives, so a depth means the same thing whatever the tiling. The view's slide is limited at grazing
// angles (the ray is never taken flatter than about 75 degrees from the normal), and the effect fades out where its depth
// spans less than a pixel, which is also where it would stop being worth its cost.
@group(2) @binding(12) var heightTex: texture_2d<f32>;

struct Parallax {
    uv: vec2<f32>,   // where the material's maps are read (the unshifted UV when nothing is marched)
    ddx: vec2<f32>,  // the unshifted UV's screen derivatives: every read at the shifted UV uses these, so the mip
    ddy: vec2<f32>,  // level follows the surface rather than the steps of the march
    depth: f32,      // metres below the top of the relief where the view ray met it (0 = on top, or not marched)
    scale: f32,      // the depth marched: the authored depth times the distance fade (0 = not marched)
    toU: vec3<f32>,  // a world vector in the tangent plane -> its change of u; the gradient of u along the surface
    toV: vec3<f32>,  // ... and of v
};

fn reliefAt(p: Parallax, uv: vec2<f32>) -> f32 {
    return textureSampleGrad(heightTex, materialSampler, uv, p.ddx, p.ddy).r;
}

// A material map read at `uv`: with the unshifted UV's gradients when the draw marches (`grad`, uniform per draw), the
// ordinary implicit read otherwise.
fn materialMap(t: texture_2d<f32>, uv: vec2<f32>, grad: bool, p: Parallax) -> vec4<f32> {
    if (grad) {
        return textureSampleGrad(t, materialSampler, uv, p.ddx, p.ddy);
    }
    return textureSample(t, materialSampler, uv);
}

// Call in uniform control flow (it takes derivatives). `n` is the geometric normal facing the camera, `v` towards the eye.
fn parallaxMarch(worldPos: vec3<f32>, uv: vec2<f32>, n: vec3<f32>, v: vec3<f32>) -> Parallax {
    var p: Parallax;
    p.uv = uv;
    p.ddx = dpdx(uv);
    p.ddy = dpdy(uv);
    let dp1 = dpdx(worldPos);
    let dp2 = dpdy(worldPos);
    // The surface's dP/du and dP/dv from the two screen derivatives, then the dual basis that turns a world offset in the
    // tangent plane back into UV.
    let det = p.ddx.x * p.ddy.y - p.ddx.y * p.ddy.x;
    if (abs(det) < 1e-20) {
        return p; // no usable UVs
    }
    var tu = (dp1 * p.ddy.y - dp2 * p.ddx.y) / det;
    var tv = (dp2 * p.ddx.x - dp1 * p.ddy.x) / det;
    tu = tu - n * dot(n, tu);
    tv = tv - n * dot(n, tv);
    let area = dot(cross(tu, tv), n);
    if (abs(area) < 1e-12) {
        return p;
    }
    p.toU = cross(tv, n) / area;
    p.toV = cross(n, tu) / area;
    let nv = dot(n, v);
    // The distance fade: how many pixels the relief's depth spans. Under a third of a pixel the march is skipped.
    let pixel = max(max(length(dp1), length(dp2)), 1e-7);
    p.scale = object.height.x * smoothstep(0.33, 1.0, object.height.x / pixel);
    if (p.scale <= 0.0 || nv <= 0.0) {
        return p;
    }
    // The view ray into the relief: its slide in UV per metre of depth, the slide limited at grazing angles.
    let lateral = -(v - n * nv) / max(nv, 0.25);
    let uvPerMetre = vec2<f32>(dot(lateral, p.toU), dot(lateral, p.toV));
    // More steps the flatter the view (a view down the normal slides nowhere and needs a quarter of them).
    let maxSteps = object.height.y;
    let steps = clamp(floor(mix(maxSteps, max(maxSteps * 0.25, 4.0), nv) + 0.5), 1.0, 64.0);
    let count = u32(steps);
    let stepDepth = p.scale / steps;
    var prevDepth = 0.0;
    var prevGap = p.scale * (1.0 - reliefAt(p, uv)); // the relief's depth minus the ray's: > 0 while the ray is above it
    var hit = 0.0;
    if (prevGap > 0.0) {
        hit = p.scale;
        for (var i = 1u; i <= count; i = i + 1u) {
            let rayDepth = stepDepth * f32(i);
            let gap = p.scale * (1.0 - reliefAt(p, uv + uvPerMetre * rayDepth)) - rayDepth;
            if (gap <= 0.0) {
                // between the last step above the relief and the first below it, where the two straight lines cross
                hit = mix(prevDepth, rayDepth, prevGap / max(prevGap - gap, 1e-9));
                break;
            }
            prevDepth = rayDepth;
            prevGap = gap;
        }
    }
    p.uv = uv + uvPerMetre * hit;
    p.depth = hit;
    return p;
}

// How much of a directional light (`toLight`, unit, towards the light) the relief blocks where the view ray met it, 0..1.
// The ray climbs from that point back to the top of the relief; each sample that finds relief above it blocks in
// proportion to how far above (a soft edge), less so the further along the climb it is.
fn parallaxShadow(p: Parallax, n: vec3<f32>, toLight: vec3<f32>) -> f32 {
    let steps = object.height.z;
    if (steps < 0.5 || p.scale <= 0.0 || p.depth <= p.scale * 0.01) {
        return 0.0;
    }
    let nl = dot(n, toLight);
    if (nl <= 0.0) {
        return 0.0; // the mesh itself faces away: its own shading already has it dark
    }
    let lateral = (toLight - n * nl) / max(nl, 0.1);
    let uvPerRise = vec2<f32>(dot(lateral, p.toU), dot(lateral, p.toV));
    let count = min(u32(steps + 0.5), 32u);
    let stepRise = p.depth / f32(count);
    let softness = 1.0 / (p.scale * 0.08);
    var blocked = 0.0;
    for (var i = 1u; i < count; i = i + 1u) {
        let rise = stepRise * f32(i);
        let rayDepth = p.depth - rise;
        let above = rayDepth - p.scale * (1.0 - reliefAt(p, p.uv + uvPerRise * rise)) - p.scale * 0.02;
        blocked = max(blocked, clamp(above * softness, 0.0, 1.0) * (1.0 - f32(i) / f32(count)));
    }
    return blocked;
}

// The ADR-036 geometric inputs a fragment can derive from screen-space derivatives:
//   x = signed curvature (1/metre; positive convex, negative concave), from how fast the normal
//       turns per unit of surface travelled: (dN/dx . dP/dx + dN/dy . dP/dy) / (|dP/dx|^2 + |dP/dy|^2)
//   y = cavity: the concave part scaled by the footprint, so it only picks up crevices small
//       enough to matter at this screen size
//   z = normal variance, 0.5 (|dN/dx|^2 + |dN/dy|^2) (Kaplanyan et al. 2016), which drives the
//       roughnessFilter op's specular anti-aliasing
//   w = footprint: world units covered by one pixel, which fades micro detail before it aliases
// Call it in uniform control flow: it takes derivatives.
fn materialGeometry(worldPos: vec3<f32>, n: vec3<f32>) -> vec4<f32> {
    let dpx = dpdx(worldPos);
    let dpy = dpdy(worldPos);
    let dnx = dpdx(n);
    let dny = dpdy(n);
    let denom = max(dot(dpx, dpx) + dot(dpy, dpy), 1e-12);
    let curvature = (dot(dnx, dpx) + dot(dny, dpy)) / denom;
    let footprint = sqrt(denom);
    let variance = 0.5 * (dot(dnx, dnx) + dot(dny, dny));
    let cavity = saturate(max(-curvature, 0.0) * footprint * 8.0);
    return vec4<f32>(curvature, cavity, variance, footprint);
}

// How fast an alpha-masked material's cutoff falls as its texture is minified, per mip level.
// 0.22 halves the cutoff over about three levels, which is roughly where a Quaternius leaf card
// starts losing coverage; it is a constant rather than a knob because preserving what the artist
// authored is not a matter of taste, and a scene that wanted the erosion could only want it by
// accident.
const kAlphaCoverageFade: f32 = 0.22;

// How far down its mip chain a 2D texture is being read, from the UV derivatives -- the quantity
// the sampler computes for itself and WGSL offers no way to ask it for. Uniform control flow only.
fn textureLodFor(uv: vec2<f32>, size: vec2<f32>) -> f32 {
    let dx = dpdx(uv) * size;
    let dy = dpdy(uv) * size;
    return max(0.5 * log2(max(dot(dx, dx), dot(dy, dy))), 0.0);
}

// The material-program inputs only the caller knows: the object-space position (before the
// deformer stack), the object id and the instance record's lanes. Entities and SDF surfaces have
// no instance, so materialInstanceZero() stands in for them.
struct MaterialInstanceInfo {
    localPosition: vec3<f32>,
    objectId: f32,
    instanceIndex: f32,   // normalised index in [0, 1]
    instanceId: f32,
    instanceRandom: vec4<f32>,
    instanceColor: vec4<f32>,
    instanceEmissive: vec4<f32>,
    tileSides: f32, // ADR-1995: a tile record's contour side dimming (see MaterialContext.tileSides)
    // ADR-904: the instance's emission variation as (hue turns, gain), read back in the vertex stage
    // for a program that writes emission and leaves the variation to the engine; (0, 1) otherwise.
    variation: vec2<f32>,
    // ADR-905: the object's emissive field at this fragment, 1 + amount * field (1 = none). A gain on
    // everything the surface emits, after the program.
    emissionField: f32,
};

fn materialInstanceZero(localPosition: vec3<f32>) -> MaterialInstanceInfo {
    var info: MaterialInstanceInfo;
    info.localPosition = localPosition;
    info.objectId = pickIndex(object.ids.x);
    info.instanceIndex = 0.0;
    info.instanceId = 0.0;
    info.instanceRandom = vec4<f32>(0.0);
    info.instanceColor = vec4<f32>(1.0);
    info.instanceEmissive = vec4<f32>(1.0);
    info.tileSides = 0.0;
    info.variation = vec2<f32>(0.0, 1.0);
    info.emissionField = 1.0;
    return info;
}

// ADR-903/905: the object's emission lane -- a hue rotation (OKLCH, lightness and chroma kept) and a
// gain -- on something the surface emits. Identity at (0, 1), which is every draw that keeps the
// defaults. A negative gain (a field below -1/amount) is no emission, not negative light.
fn emissionLane(e: vec3<f32>, hue: f32, gain: f32) -> vec3<f32> {
    var o = e;
    if (hue != 0.0) {
        o = hueShift(o, hue);
    }
    return o * max(gain, 0.0);
}

// Everything one fragment needs to fill the auxiliary targets as well as the colour (ADR-035).
struct ShadeResult {
    color: vec4<f32>,
    normal: vec3<f32>,     // the shading normal, after normal mapping
    roughness: f32,
    emission: vec3<f32>,
    bloomWeight: f32,
    flags: f32,            // 1 = lit, 2 = emissive, 4 = transparent
};

// The whole material evaluation for one fragment. `colorMul` / `emissiveMul` are per-instance
// multipliers on the base colour and emissive (vec3(1.0) for entities). May discard (alpha mask).
// Without instance information (entities before ADR-030 wiring): the object's own local position.
fn shadePbr(worldPos: vec3<f32>, normalIn: vec3<f32>, uv: vec2<f32>, frontFacing: bool,
            colorMul: vec3<f32>, emissiveMul: vec3<f32>, screenUv: vec2<f32>) -> vec4<f32> {
    return shadeSurface(worldPos, normalIn, uv, frontFacing, colorMul, emissiveMul,
                        materialInstanceZero(vec3<f32>(0.0)), screenUv).color;
}

fn shadePbrInstanced(worldPos: vec3<f32>, normalIn: vec3<f32>, uv: vec2<f32>, frontFacing: bool,
                     colorMul: vec3<f32>, emissiveMul: vec3<f32>, info: MaterialInstanceInfo,
                     screenUv: vec2<f32>) -> vec4<f32> {
    return shadeSurface(worldPos, normalIn, uv, frontFacing, colorMul, emissiveMul, info, screenUv).color;
}

// ADR-1818: the single-scattering directional albedo Ess(nDotV, roughness) of the specular lobe for f0 = 1, which is
// the split-sum LUT's A + B. Taken from the LUT where the scene has an IBL (the same integral its specular uses) and
// from Karis's analytic fit of that LUT otherwise, so the direct lights of a scene without an environment are
// compensated too. Returns the compensation factor 1 + f0 (1 / Ess - 1); exactly 1 with the frame flag off
// (`frame.lightCounts.w`, QualitySettings::multiScatter, the `nomultiscatter` arm).
fn specularEnergyCompensation(nDotV: f32, roughness: f32, f0: vec3<f32>) -> vec3<f32> {
    if (frame.lightCounts.w < 0.5) {
        return vec3<f32>(1.0);
    }
    var ess: f32;
    if (frame.envParams.w > 0.5) {
        let dfg = textureSampleLevel(brdfLut, iblSampler, vec2<f32>(nDotV, roughness), 0.0).rg;
        ess = dfg.x + dfg.y;
    } else {
        let c0 = vec4<f32>(-1.0, -0.0275, -0.572, 0.022);
        let c1 = vec4<f32>(1.0, 0.0425, 1.04, -0.04);
        let r = roughness * c0 + c1;
        let a004 = min(r.x * r.x, exp2(-9.28 * nDotV)) * r.x + r.y;
        let ab = vec2<f32>(-1.04, 1.04) * a004 + r.zw;
        ess = ab.x + ab.y;
    }
    return vec3<f32>(1.0) + f0 * (1.0 / clamp(ess, 0.05, 1.0) - 1.0);
}

fn shadeSurface(worldPos: vec3<f32>, normalIn: vec3<f32>, uv: vec2<f32>, frontFacing: bool,
                colorMul: vec3<f32>, emissiveMul: vec3<f32>, info: MaterialInstanceInfo,
                screenUv: vec2<f32>) -> ShadeResult {
    var result: ShadeResult;
    result.normal = normalize(normalIn);
    result.roughness = 1.0;
    result.emission = vec3<f32>(0.0);
    result.bloomWeight = max(object.ids.z, 0.0);
    result.flags = 1.0;
    // ADR-133: this draw's material tier and its local-light budget. Uniform across the draw, so
    // every branch below that reads `tier` is wave-uniform -- the condition ADR-118 measured a
    // saving to need. `tier == 0` is byte for byte the pre-ADR-133 shader.
    let tier = select(materialTierOf(), proceduralRungTierOf(proceduralRungTier()), kProceduralDraw);
    let tierLocalLights = materialTierLocalLights(tier);
    let texMask = u32(object.flags.w + 0.5);
    let hasBaseColor = (texMask & 1u) != 0u;
    let hasMetalRough = (texMask & 2u) != 0u;
    let hasNormal = (texMask & 4u) != 0u;
    let hasEmissive = (texMask & 8u) != 0u;
    let hasOcclusion = (texMask & 16u) != 0u;

    // The geometric normal (front-facing corrected) and the view vector: the material program's
    // `normal` / `viewDirection` / Fresnel inputs, and the frame the normal map perturbs below.
    var n = normalize(normalIn);
    if (!frontFacing) {
        n = -n;
    }
    // ADR-111: kept before anything perturbs `n`. This is the normal of the surface the depth
    // prepass and the shadow maps actually rasterised, and it is what every shadow term is biased
    // along; `n` below becomes the shading normal and is what the BRDF uses. See ShadeContext in
    // lighting.wgsl for why they have to be two different vectors.
    let geoNormal = n;
    let v = normalize(frame.cameraPos.xyz - worldPos);
    // ADR-3377: a marched surface has no triangles.
    if (kForRender && !kMarchedDraw) {
        let facet = cross(dpdx(worldPos), dpdy(worldPos));
        let size = length(facet);
        if (size > 1e-20) {
            triangleNormal = facet * (sign(dot(facet, v)) / size);
        }
    }

    // ---- ADR-3147: the height map's parallax ----
    // The gate is uniform per draw (the texture mask, the tier, the frame's styled switch), so the march's derivatives are
    // taken in uniform control flow and every map read below can switch to explicit gradients on the same condition. A
    // draw without a height map takes none of it and reads its maps exactly as before.
    let marchDraw = LIT_HEIGHT && (texMask & 32u) != 0u && tier == 0u && frame.lightCounts.z < 0.5;
    var parallax: Parallax;
    var surfaceUv = uv;
    if (marchDraw) {
        parallax = parallaxMarch(worldPos, uv, n, v);
        surfaceUv = parallax.uv;
    }

    // ---- procedural material program (ADR-030, ADR-036) ----
    var matColor = object.baseColor;        // rgb = base colour, a = opacity
    var matEmissive = object.emissive;      // rgb = emissive colour, w = intensity
    var matRoughMetal = object.material.xy; // x = roughness, y = metallic
    var programNormal = vec3<f32>(0.0, 0.0, 1.0); // tangent-space perturbation the program asked for
    var programOcclusion = 1.0;
    let programIndex = select(-1, materialSelect.program, LIT_PROGRAMS);
    let viewDepth = max(dot(worldPos - frame.cameraPos.xyz, frame.cameraForward.xyz), 1e-4);
    // The screen-space geometry, the tangent frame and the ambient occlusion the program reads
    // (ADR-036). All three are hoisted out of the branches that use them because they take
    // derivatives, which WGSL only allows in uniform control flow; the guards below are uniform
    // (they read the material's select and the object's flags), so a fragment with no program and
    // no normal map pays for none of it.
    var geometry = vec4<f32>(0.0);
    var localFootprint = vec2<f32>(0.0); // ADR-1976
    var pixelMetres = 0.0; // ADR-3150: a pixel's size across the view (the shorter screen axis: not stretched by a grazing view)
    var tangentFrame = mat3x3<f32>(vec3<f32>(1.0, 0.0, 0.0), vec3<f32>(0.0, 1.0, 0.0), n);
    var occlusion: AoSample;
    occlusion.visibility = 1.0;
    occlusion.bentNormal = n;
    var sampledOcclusion = false;
    if ((programIndex >= 0 || hasNormal) && frame.lightCounts.z < 0.5) {
        tangentFrame = cotangentFrame(n, worldPos, uv);
    }
    // A leaf card's alpha is a coverage mask, and every mip level averages it towards its own mean,
    // so a fixed cutoff eats a little more of the leaf at each level: a crown that is solid up close
    // erodes with distance into a handful of specks that crawl as the camera moves. Scaling the
    // cutoff down as the texture is minified holds roughly the coverage that was authored. Castano
    // (2010) computes the exact per-level scale offline from each mip's alpha histogram; this is the
    // one-line approximation of it, and the derivatives are the same two the block below takes.
    // Hoisted here because it takes them, and the guard is uniform: both terms are per-draw.
    var alphaCutoff = object.flags.y;
    if (object.flags.x > 0.5 && object.flags.x < 1.5 && hasBaseColor) {
        let lod = textureLodFor(uv, vec2<f32>(textureDimensions(baseColorTex, 0)));
        alphaCutoff = alphaCutoff * exp2(-lod * kAlphaCoverageFade);
    }
    // scene::MaterialGate: a gated program runs only on the instances and at the camera distances it
    // admits, and a fragment it refuses takes the program-less path below exactly -- no interpreter,
    // no early ambient-occlusion read, the material's own emission lane. That varies per fragment,
    // so it is not uniform control flow; the geometry's derivatives stay behind the per-draw guard,
    // where they were, and are simply unused on a refused fragment. For a program with no gate
    // `programRuns` is `programIndex >= 0`, and nothing about it changes. The distance is the one
    // the program's own `cameraDistance` input reads.
    let programRuns = programIndex >= 0 &&
                      materialProgramAdmits(programIndex, info.instanceRandom, distance(frame.cameraPos.xyz, worldPos));
    if (programIndex >= 0) {
        geometry = materialGeometry(worldPos, n);
        localFootprint = fwidth(info.localPosition.xz); // ADR-1976: uniform per draw, as the geometry's derivatives
        pixelMetres = min(length(dpdx(worldPos)), length(dpdy(worldPos)));
    }
    if (programRuns) {
        occlusion = sampleAmbientOcclusion(screenUv, viewDepth, n);
        sampledOcclusion = true;
    }
    var relief: MatRelief; // ADR-3150 (scale 0: not marched)
    relief.scale = 0.0;
    if (programRuns) {
        var ctx = materialContextZero();
        ctx.worldPosition = worldPos;
        ctx.localPosition = info.localPosition;
        ctx.normal = n;
        ctx.uv = surfaceUv; // ADR-3147: where the relief puts this pixel
        ctx.objectId = info.objectId;
        ctx.instanceIndex = info.instanceIndex;
        ctx.instanceId = info.instanceId;
        ctx.instanceRandom = info.instanceRandom;
        ctx.instanceColor = info.instanceColor;
        ctx.instanceEmissive = info.instanceEmissive;
        ctx.tileSides = info.tileSides; // ADR-1995
        ctx.time = frame.params.x;
        ctx.audio = frame.audio;
        ctx.audioBands = frame.audioBands;
        ctx.beat = frame.beat;
        ctx.tileGlow = frame.tileGlow; // ADR-1963
        ctx.landingGlow = frame.landingGlow; // ADR-1960
        ctx.keyLightDirection = frame.keyLightDirection; // ADR-1967
        ctx.keyLightColor = frame.keyLightColor;
        ctx.skyAmbient = frame.skyAmbient;
        ctx.viewDirection = v;
        ctx.depth = distance(frame.cameraPos.xyz, worldPos);
        ctx.curvature = geometry.x;
        ctx.cavity = geometry.y;
        ctx.normalVariance = geometry.z;
        ctx.footprint = geometry.w;
        ctx.localFootprint = localFootprint;
        ctx.occlusion = occlusion.visibility;
        ctx.materialId = object.ids.y;
        // ADR-1642: the frame `programNormal` is applied in below, so a texture-normal op can answer in it.
        ctx.tangent = tangentFrame[0];
        ctx.bitangent = tangentFrame[1];
        // ADR-904: what this instance would emit with no program, variation included.
        ctx.materialEmission = vec4<f32>(object.emissive.rgb * emissiveMul * object.emissive.w, 1.0);
        // ADR-3150: a program with a relief (a terrain's height-mapped ground) is marched from above, and the program then
        // reads its maps where the view ray met the relief. Texture-mask bit 64, set by the renderer per draw; the march
        // takes no derivatives (its reads name their mip), so the per-fragment gate above is no obstacle.
        if (LIT_HEIGHT && MAT_PROGRAM_TEXTURES && (texMask & 64u) != 0u && tier == 0u && frame.lightCounts.z < 0.5) {
            relief = materialReliefMarch(programIndex, worldPos, geoNormal, v, ctx.uv.y, geometry.w, pixelMetres,
                                         object.height.y);
            ctx.worldPosition = worldPos + relief.offset;
        }
        var base = materialResultZero();
        base.baseColor = object.baseColor.rgb;
        base.metallic = object.material.y;
        base.roughness = object.material.x;
        base.emission = object.emissive.rgb * object.emissive.w;
        base.opacity = object.baseColor.a;
        let program = evaluateMaterialProgramFast(programIndex, ctx, base); // ADR-1493
        // The program's emission is a finished radiance, so the intensity lane becomes 1.
        matColor = vec4<f32>(program.baseColor, program.opacity);
        shadeOpacity = clamp(program.opacity, 0.0, 1.0); // ADR-1996
        matEmissive = vec4<f32>(program.emission, 1.0);
        matRoughMetal = vec2<f32>(program.roughness, program.metallic);
        programNormal = program.normal;
        programOcclusion = program.occlusion;
    }

    // ---- ADR-903/904/905: the emission lane, and the instance's variation exactly once ----
    //
    // The lane is the object's own (object.emission: a node's boost, a part's gain, a scatter
    // layer's gain and hue) times its emissive field, applied below to everything the surface emits,
    // an effect's added glow included. The instance's variation is a per-channel multiplier made
    // against the MATERIAL's emissive colour: exact on the material's own emission, which keeps it;
    // meaningless on a program's, which owns its colour (ADR-179). So when a program writes emission
    // the multiplier is dropped and the variation comes back as the rotation and gain it was made
    // from, on the surface's own emission -- unless the program read the instance's emission itself,
    // in which case it has applied it and gets neither. Once, always.
    var ownEmissiveMul = emissiveMul;
    var ownHue = 0.0;  // the instance's variation, on the surface's OWN emission only
    var ownGain = 1.0;
    let laneHue = object.emission.y;
    let laneGain = object.emission.x * info.emissionField;
    if (programRuns) {
        let programFlags = materialProgramFlags(programIndex);
        if ((programFlags & MAT_FLAG_WRITES_EMISSION) != 0) {
            ownEmissiveMul = vec3<f32>(1.0);
            if ((programFlags & MAT_FLAG_EMISSION_READS_INSTANCE) == 0) {
                ownHue = info.variation.x;
                ownGain = info.variation.y;
            }
        }
    }

    var baseColor = matColor * vec4<f32>(colorMul, 1.0);
    if (hasBaseColor) {
        if (frame.lightCounts.z < 0.5 || object.flags.z > 0.5) {
            baseColor = baseColor * materialMap(baseColorTex, surfaceUv, marchDraw, parallax);
        } else if (object.flags.x > 0.5) {
            baseColor.a *= materialMap(baseColorTex, surfaceUv, marchDraw, parallax).a;
        }
    }
    let alphaMode = object.flags.x;
    if (alphaMode > 0.5 && alphaMode < 1.5 && baseColor.a < alphaCutoff) {
        discard;
    }
    let alpha = select(1.0, baseColor.a, alphaMode > 1.5);

    // ---- Wave 2 (FXL): the clip and the hue cycle on the base colour ----
    // Both behind their own flag bit, read from the lanes the includer filled behind `fxA.z != 0`.
    let fxSurface = select(0u, u32(entityFxLanes.a.z + 0.5), LIT_FX);
    var fxEdge = vec3<f32>(0.0);
    if ((fxSurface & FX_CLIP) != 0u) {
        // The same test `fs_depth` makes (`fxClipped`), so the prepass and the shadows lose exactly
        // these fragments. Discarded by the includer at the end of its entry point; see above.
        let keep = fxClipKeep(worldPos) - entityFxLanes.clip.y;
        fxClipDiscard = keep < 0.0;
        let w = max(entityFxLanes.clip.z, 1e-4);
        fxEdge = entityFxLanes.clipEdge.rgb * (1.0 - smoothstep(0.0, w, keep));
        if (u32(entityFxLanes.clip.x + 0.5) == 1u) {
            // A dissolve chars just behind its burning edge.
            let charred = 1.0 - smoothstep(w, 3.0 * w, keep);
            baseColor = vec4<f32>(baseColor.rgb * (1.0 - 0.85 * charred), baseColor.a);
        }
    }
    var fxHue = 0.0;
    if ((fxSurface & FX_HUE) != 0u) {
        fxHue = fxHueTurns(worldPos);
        if (entityFxExt.hue0.w < 0.5 || entityFxExt.hue0.w > 1.5) {
            baseColor = vec4<f32>(fxHueRotate(baseColor.rgb, fxHue), baseColor.a);
        }
    }

    // ---- ADR-703: the entity's effect lanes (FXL) ----
    //
    // `fxFlags == 0` is every draw no lane effect touches, and the branch below is skipped whole --
    // uniform per draw (ADR-118), since the lanes come from the object uniform. Inside it, the gain
    // (times the travelling band, per fragment) scales the material's OWN emission through its
    // intensity lane -- so its emissive texture and the built-in Fresnel rim below scale with it --
    // and the added glow and rim are computed here and added after the texture, scaled by the same
    // gain: emission = (own * tint + added + rim) * gain * band, all before fog.
    let fxFlags = select(0u, u32(entityFxLanes.a.z + 0.5), LIT_FX);
    var fxAdded = vec3<f32>(0.0);
    if (fxFlags != 0u) {
        var gain = max(entityFxLanes.a.x, 0.0);
        if ((fxFlags & 4u) != 0u) {
            gain = gain * fxBandAt(worldPos);
        }
        matEmissive = vec4<f32>(matEmissive.rgb * entityFxLanes.b.rgb, matEmissive.w * gain);
        if ((fxFlags & 2u) != 0u) {
            let facing = clamp(dot(n, v), 0.0, 1.0);
            let rim = entityFxLanes.rim.rgb * pow(1.0 - facing, max(entityFxLanes.rim.w, 0.05));
            fxAdded = (entityFxLanes.add.rgb + rim) * gain;
        }
        // Wave 2: the patterns and the kicker are added light like the glow, under the same gain (a
        // Pulse on the owner pulses them); the clip's edge is its own light and is not.
        if ((fxFlags & (FX_BIO | FX_VEINS | FX_RIM_LIGHT)) != 0u) {
            let nDotV = clamp(dot(n, v), 0.0, 1.0);
            var pattern = vec3<f32>(0.0);
            if ((fxFlags & FX_BIO) != 0u) {
                pattern = pattern + fxBioAt(worldPos, viewDepth, nDotV);
            }
            if ((fxFlags & FX_VEINS) != 0u) {
                pattern = pattern + fxVeinsAt(worldPos, viewDepth, nDotV);
            }
            if ((fxFlags & FX_RIM_LIGHT) != 0u) {
                pattern = pattern + fxRimLightAt(n, v);
            }
            fxAdded = fxAdded + pattern * gain;
        }
        if ((fxFlags & FX_HUE) != 0u && entityFxExt.hue0.w > 0.5) {
            matEmissive = vec4<f32>(fxHueRotate(matEmissive.rgb, fxHue), matEmissive.w);
            fxAdded = fxHueRotate(fxAdded, fxHue);
        }
        fxAdded = fxAdded + fxEdge;
    }
    // ADR-1284: the emissive texture localises the emission, so it localises the grazing rim below too: a
    // glTF-correct asset (factor 1, colour and placement in the texture) used to get a neutral rim over its
    // whole surface, glowing even where the texture emits nothing. Without a texture this is 1, bit for bit.
    var emissiveTexel = vec3<f32>(1.0);
    if (hasEmissive) {
        emissiveTexel = materialMap(emissiveTex, surfaceUv, marchDraw, parallax).rgb;
    }
    let emissiveBase = matEmissive.rgb * ownEmissiveMul * emissiveTexel;
    var emissive = emissiveBase * matEmissive.w;
    // ADR-903/904: the instance's variation on the surface's own emission, then the object's lane on
    // the finished emission -- after the program, the texture and every FXL lane (whose gain it
    // multiplies and whose hue it adds to) -- and before the waves, which amplify what the surface
    // actually emits, and before the fog. One rotation where no effect adds light (uniform per draw).
    if (fxFlags != 0u) {
        emissive = emissionLane(emissive, ownHue, ownGain) + fxAdded;
        emissive = emissionLane(emissive, laneHue, laneGain);
    } else {
        emissive = emissionLane(emissive, ownHue + laneHue, ownGain * laneGain);
    }
    // ADR-2124: a Shockwave's front through the world lights a band on every surface it crosses, and what already
    // glows flares (uniform branch: no front, no change)
    if (frame.pulseInfo.x > 0.5) {
        emissive = emissive + pulseFlash(worldPos, emissive);
    }
    if (frame.contactGlow.w > 0.5) { // ADR-3238
        emissive = emissive + contactGlow(worldPos, n, baseColor.rgb, object.ids.w > 0.5);
    }

    // ADR-3247: what contacts have left in the ground. Only the ground itself: not characters, plants or things that move.
    var mark: GroundMark;
    if (frame.contactMarks.w > 0.5 && object.ids.w < 0.5 && object.press.w < 0.5 && object.flags.z < 0.5 && alphaMode < 0.5) {
        mark = contactMark(worldPos, geoNormal, v);
        n = markedNormal(n, mark.slope);
        let kept = baseColor.rgb * (1.0 - mark.stain.a) + mark.stain.rgb;
        baseColor = vec4<f32>(kept * (1.0 - 0.5 * mark.wet) * (1.0 - 0.5 * mark.shade), baseColor.a);
        programOcclusion = programOcclusion / (1.0 + 7.0 * mark.dent);
    }

    if (object.flags.z > 0.5) { // unlit
        // ADR-207: additive, even here. An unlit surface is one the lighting does not reach, not one
        // the world cannot touch.
        let fx = litWavesAt(worldPos, n, emissive);
        result.color = vec4<f32>(applyFog(baseColor.rgb + emissive + fx.radiance, worldPos), alpha);
        result.normal = n;
        result.emission = baseColor.rgb + emissive + fx.radiance;
        result.bloomWeight = max(result.bloomWeight, fx.bloom);
        if ((fxFlags & 8u) != 0u) { // ADR-703: Bloom Source (an unlit surface's emission is already all of it)
            result = fxBloomShare(result, baseColor.rgb + emissive + fx.radiance);
        }
        result.flags = 2.0;
        return result;
    }

    // ---- ADR-1071: cel lighting ----
    //
    // Before the scene-wide styled path, so a toon material is toon whatever `environment.stylized`
    // says. The gate is the object's uniform, so a draw takes this branch whole. Flat by design: no
    // normal map, no IBL, no screen-space AO (its noise is exactly what a flat tone would print);
    // the program's colour and emission, the effect lanes, the waves and the fog all still apply.
    if (LIT_TOON && object.toon0.x > 0.5) {
        let roughness = clamp(matRoughMetal.x, 0.15, 1.0);
        var context: ShadeContext;
        context.worldPos = worldPos;
        context.normal = n;
        context.geoNormal = geoNormal;
        context.view = v;
        context.diffuseColor = baseColor.rgb;
        context.f0 = vec3<f32>(0.04);
        context.roughness = roughness;
        context.alpha = roughness * roughness;
        context.nDotV = max(dot(n, v), 0.0);
        context.screenUv = screenUv;
        context.viewDepth = viewDepth;
        context.rotation = gradientNoise(screenUv * frame.targetSize.xy) * 6.28318531;
        context.jitter = 0.5;
        context.maskable = alphaMode < 1.5;
        context.tier = tier;
        context.localLightBudget = tierLocalLights;
        context.toon = object.toon0;
        context.toonHighlight = object.toon2.w;
        let lighting = directLighting(context);
        // The shadow tone: the albedo times the shadow colour times the ambient floor.
        let ambient = baseColor.rgb * object.toon1.rgb;
        // The rim: a hard band round the silhouette, emitted (it blooms). `toon1.w` is its width as a
        // share of a sphere's radius -- the outer w of the disc, where N.V < sqrt(1 - (1 - w)^2) -- so
        // 0.25 reads as a quarter of the way in on a round thing, whatever its size on screen.
        var rim = vec3<f32>(0.0);
        if (object.toon1.w > 0.0) {
            let s = max(object.toon0.y, 1e-3);
            let inner = 1.0 - object.toon1.w;
            let edge = sqrt(max(1.0 - inner * inner, 0.0));
            rim = object.toon2.rgb * (1.0 - smoothstep(edge - s, edge + s, context.nDotV));
        }
        let fx = litWavesAt(worldPos, n, emissive);
        let radiance = lighting.diffuse + lighting.specular + ambient + emissive + rim + fx.radiance;
        result.color = vec4<f32>(applyFog(radiance, worldPos), alpha);
        result.normal = n;
        result.roughness = roughness;
        result.emission = emissive + rim + fx.radiance;
        result.bloomWeight = max(result.bloomWeight, fx.bloom);
        if ((fxFlags & 8u) != 0u) { // ADR-703: Bloom Source
            result = fxBloomShare(result, radiance);
        }
        result.flags = select(1.0, 3.0, dot(result.emission, result.emission) > 1e-6);
        if (alphaMode > 1.5) {
            result.flags = result.flags + 4.0;
        }
        return result;
    }

    if (LIT_STYLED && frame.lightCounts.z > 0.5) {
        let roughness = clamp(matRoughMetal.x, 0.15, 1.0);
        var context: ShadeContext;
        context.worldPos = worldPos;
        context.normal = n;
        context.geoNormal = geoNormal;
        context.view = v;
        context.diffuseColor = baseColor.rgb;
        context.f0 = vec3<f32>(0.04);
        context.roughness = roughness;
        context.alpha = roughness * roughness;
        context.nDotV = max(dot(n, v), 0.0);
        context.screenUv = screenUv;
        context.viewDepth = viewDepth;
        context.rotation = gradientNoise(screenUv * frame.targetSize.xy) * 6.28318531;
        context.jitter = 0.5;
        context.maskable = alphaMode < 1.5; // ADR-087: blended surfaces are not in the depth prepass
        context.tier = tier;
        context.localLightBudget = tierLocalLights;
        let lighting = directLighting(context);
        // The flat tier's AO budget is zero: it takes the ambient unoccluded. A material program
        // may already have sampled it, in which case the read is spent whatever this says.
        if (!sampledOcclusion && tier < 2u) {
            occlusion = sampleAmbientOcclusion(screenUv, viewDepth, n);
        }
        // The styled path's ambient carries most of a night landscape, so screen-space AO applied
        // to it at full depth writes its own sampling noise straight into the largest term in the
        // image -- visible as a faint lattice on open ground, and absent from the PBR control where
        // ambient is one contributor among several. frame.styledSky.w is the floor that keeps the
        // contact darkening without printing the noise; a scene that wants deeper contact should
        // reach for the ground ambient below, which is smooth, rather than for this.
        let visibility = mix(frame.styledSky.w, 1.0,
                             clamp(occlusion.visibility * programOcclusion, 0.0, 1.0));
        let hemisphere = mix(frame.styledGround.rgb, frame.styledSky.rgb, n.y * 0.5 + 0.5);
        let ambient = baseColor.rgb * hemisphere * visibility;
        let edge = pow(1.0 - context.nDotV, 4.0) * smoothstep(-0.2, 0.7, n.y);
        let rim = baseColor.rgb * vec3<f32>(0.25, 0.45, 0.5) * edge * 0.16;
        // ADR-207: the world-effect contribution, added to the radiance *before* fog so a wave far
        // down a valley is seen through the air that is between it and the eye, and added to the
        // emission target so the bloom chain sees it too.
        let fx = litWavesAt(worldPos, n, emissive);
        // ADR-230 §6: the sky's light on the ground. Multiplied by the albedo because it is
        // *incoming light* and not paint -- adding it flat would lift every black surface in the
        // valley to the aurora's colour, which is the "flattens the scene" failure §6 warns about.
        // It is deliberately absent from `result.emission`: illumination is not emission, and a
        // ground wash that blooms is a ground wash nobody can control.
        let skyLit = litAtmosphereGroundAt(worldPos, n) * baseColor.rgb;
        result.color = vec4<f32>(applyFog(lighting.diffuse + lighting.specular + ambient + emissive + rim
                                          + fx.radiance + skyLit,
                                         worldPos), alpha);
        result.normal = n;
        result.roughness = roughness;
        result.emission = emissive + fx.radiance;
        result.bloomWeight = max(result.bloomWeight, fx.bloom);
        if ((fxFlags & 8u) != 0u) { // ADR-703: Bloom Source -- the same sum the colour fogs, pre-fog
            result = fxBloomShare(result, lighting.diffuse + lighting.specular + ambient + emissive + rim
                                          + fx.radiance + skyLit);
        }
        result.flags = select(1.0, 3.0, dot(result.emission, result.emission) > 1e-6);
        if (alphaMode > 1.5) {
            result.flags = result.flags + 4.0;
        }
        return result;
    }

    var roughness = matRoughMetal.x;
    var metallic = matRoughMetal.y;
    if (hasMetalRough) {
        let mr = materialMap(metallicRoughnessTex, surfaceUv, marchDraw, parallax);
        roughness = roughness * mr.g;
        metallic = metallic * mr.b;
    }
    roughness = clamp(roughness * (1.0 - surfaceDetail().polish), 0.045, 1.0); // ADR-1149 (0 off the regions)
    metallic = clamp(metallic, 0.0, 1.0);
    if (frame.contactMarks.w > 0.5) { // ADR-3247
        roughness = mix(roughness, min(roughness, 0.14), mark.wet);
    }
    var ao = programOcclusion; // ADR-036: the program's own occlusion channel
    if (hasOcclusion) {
        let occ = materialMap(occlusionTex, surfaceUv, marchDraw, parallax).r;
        ao = ao * (1.0 + object.material.w * (occ - 1.0));
    }

    // ADR-036: the program's tangent-space normal first, then the material's normal map over it
    // (reoriented, so the two compose rather than one replacing the other).
    var mapNormal = programNormal;
    var perturb = programNormal.z < 0.99999;
    if (hasNormal && tier < 2u) {
        var mapN = materialMap(normalTex, surfaceUv, marchDraw, parallax).xyz * 2.0 - 1.0;
        mapN = vec3<f32>(mapN.xy * object.material.z, mapN.z);
        mapNormal = matReorientNormal(mapNormal, normalize(mapN));
        perturb = true;
    }
    if (perturb) {
        n = normalize(tangentFrame * mapNormal);
        if (frame.contactMarks.w > 0.5) { // ADR-3247: the print's shape over the surface's own
            n = markedNormal(n, mark.slope);
        }
    }
    let nDotV = max(dot(n, v), 1e-4);

    let albedo = baseColor.rgb;
    var f0 = mix(vec3<f32>(0.04), albedo, metallic);
    // ADR-1143: thin-film interference as a tint on f0, so it reaches every light's Fresnel (punctual,
    // representative-point and the LTC area lights' f0 term) and the IBL split sum's kS below. The gate
    // is the draw's uniform: a material with no film never enters.
    // ADR-1149: plus the regions' film (0 on every path but an engraved SDF, so the sum is the uniform).
    if (LIT_OPTICS && (object.optics.x > 0.0 || surfaceDetail().film > 0.0)) {
        let substrate = dot(f0, vec3<f32>(0.2126, 0.7152, 0.0722));
        f0 = clamp(f0 * thinFilmTint(nDotV, object.optics.x + surfaceDetail().film, object.optics.y, substrate, metallic),
                   vec3<f32>(0.0), vec3<f32>(1.0));
    }
    var diffuseColor = albedo * (1.0 - metallic);
    var keptDiffuse = 1.0; // ADR-1819
    if (LIT_TRANSMISSION) {
        keptDiffuse = 1.0 - clamp(object.refraction1.w, 0.0, 1.0);
        diffuseColor = diffuseColor * keptDiffuse;
    }
    let alphaR = roughness * roughness;

    // ADR-1143: the anisotropy tangent. A mesh whose material has a normal map has a tangent frame (the
    // one the map is decoded in, from its UVs) and the lobe follows its U direction. Nothing else in the
    // engine carries a tangent -- SDF surfaces, procedural geometry and a mesh with no normal map -- so
    // the reference is the object's local +Y axis (the model matrix's second column; its +X where +Y is
    // along the normal), projected into the tangent plane. On a sphere that is the meridians: a turned
    // or brushed finish whose highlight runs pole to pole. Either way the tangent is then turned about
    // the normal by `rotation`, counter-clockwise looking down the normal.
    var anisoT = vec3<f32>(0.0);
    var anisoB = vec3<f32>(0.0);
    let detail = surfaceDetail(); // ADR-1152 (the zero record on every path but an engraved SDF)
    if (LIT_OPTICS && object.optics.z != 0.0) {
        var reference = normalize(object.model[1].xyz);
        if (hasNormal) {
            reference = tangentFrame[0];
        }
        if (dot(detail.tangent, detail.tangent) > 0.5) {
            reference = detail.tangent; // ADR-1152: the engraving's line direction
        }
        var t0 = reference - n * dot(n, reference);
        if (dot(t0, t0) < 1e-6) {
            let fallback = normalize(object.model[0].xyz);
            t0 = fallback - n * dot(n, fallback);
        }
        t0 = normalize(t0);
        let b0 = cross(n, t0);
        let c = cos(object.optics.w);
        let sn = sin(object.optics.w);
        anisoT = t0 * c + b0 * sn;
        anisoB = cross(n, anisoT);
    }

    // ---- direct lighting (ADR-033): clustered, area-aware, shadowed ----
    var ctx: ShadeContext;
    ctx.worldPos = worldPos;
    ctx.normal = n;
    ctx.geoNormal = geoNormal;
    ctx.view = v;
    ctx.diffuseColor = diffuseColor;
    ctx.f0 = f0;
    ctx.roughness = roughness;
    ctx.alpha = alphaR;
    ctx.nDotV = nDotV;
    ctx.screenUv = screenUv;
    ctx.viewDepth = viewDepth;
    // Deterministic per-pixel rotation and ray offset: the frame index enters through the sample
    // position, never a wall clock, so the same frame renders identically twice.
    let noise = gradientNoise(screenUv * frame.targetSize.xy);
    ctx.rotation = noise * 6.28318531;
    ctx.jitter = noise;
    ctx.maskable = alphaMode < 1.5; // ADR-087: blended surfaces are not in the depth prepass
    ctx.tier = tier;
    ctx.localLightBudget = tierLocalLights;
    ctx.anisotropy = select(0.0, object.optics.z, LIT_OPTICS); // ADR-1143 (0 = the isotropic lobe)
    ctx.anisoT = anisoT;
    ctx.anisoB = anisoB;
    // ADR-3147: the relief's own shadows from the first two directional lights (the clustered path's light buffer).
    if (marchDraw && frame.clusterParams.w > 0.5) {
        let directionalCount = u32(frame.lightCounts.x + 0.5);
        if (directionalCount > 0u) {
            ctx.heightShadow.x = parallaxShadow(parallax, geoNormal, -sceneLights[0].directionRange.xyz);
        }
        if (directionalCount > 1u) {
            ctx.heightShadow.y = parallaxShadow(parallax, geoNormal, -sceneLights[1].directionRange.xyz);
        }
    }
    // ADR-3150: the terrain relief's own shadows, the same climb through the blended relief.
    if (relief.scale > 0.0 && frame.clusterParams.w > 0.5) {
        let directionalCount = u32(frame.lightCounts.x + 0.5);
        if (directionalCount > 0u) {
            ctx.heightShadow.x = materialReliefShadow(programIndex, relief, worldPos, geoNormal,
                                                      -sceneLights[0].directionRange.xyz, geometry.w, object.height.z);
        }
        if (directionalCount > 1u) {
            ctx.heightShadow.y = materialReliefShadow(programIndex, relief, worldPos, geoNormal,
                                                      -sceneLights[1].directionRange.xyz, geometry.w, object.height.z);
        }
    }
    var lit: LightSample;
    if (!LIT_SSR) {
        lit = directLighting(ctx); // ADR-1820: the SSR pass adds only the reflection's difference
    }
    // ADR-1818: multiple-scattering energy compensation (Fdez-Aguera 2019; Filament's `energyCompensation`). A
    // microfacet BRDF that scatters once loses the light that bounces between microfacets before it leaves, so rough
    // metals come out too dark. 1 - Ess(nDotV, roughness) of the energy is missing, and scaling every specular lobe by
    // 1 + f0 (1 / Ess - 1) puts it back.
    let energyCompensation = specularEnergyCompensation(nDotV, roughness, f0);
    let direct = lit.diffuse + lit.specular * energyCompensation;

    // ---- ambient occlusion (ADR-034): applied to ambient diffuse, and to specular via the bent normal ----
    // A material program already sampled it above (it can read the visibility); otherwise sample
    // it now, on the lit path only.
    if (!sampledOcclusion && tier < 2u) {
        occlusion = sampleAmbientOcclusion(screenUv, viewDepth, n);
    }
    let aoStrength = clamp(frame.aoParams.x, 0.0, 4.0);
    let visibility = clamp(mix(1.0, occlusion.visibility, aoStrength), 0.0, 1.0);
    let bentNormal = normalize(mix(n, occlusion.bentNormal, aoStrength * 0.9));
    // Frostbite's specular occlusion from the visibility cone (Lagarde & de Rousiers 2014).
    let specularOcclusion =
        clamp(pow(nDotV + visibility, exp2(-16.0 * roughness - 1.0)) - 1.0 + visibility, 0.0, 1.0);

    // ---- image-based lighting (split sum) or hemispheric fallback ----
    var ambient: vec3<f32>;
    let kS = fresnelSchlickRoughness(nDotV, f0, roughness);
    let kD = (vec3<f32>(1.0) - kS) * (1.0 - metallic);
    if (frame.envParams.w > 0.5 && tier < 2u) {
        var r = reflect(-v, n);
        // ADR-1143: the split sum's prefiltered map and LUT are isotropic. An anisotropic lobe is
        // approximated by bending the normal the reflection is taken about towards the plane that
        // contains the stretch direction (the bent-normal trick of McAuley's 2015 Far Cry 4 talk, as
        // Filament does), scaled down on very smooth surfaces where the stretch is sub-pixel.
        if (LIT_OPTICS && object.optics.z != 0.0) {
            let direction = select(anisoT, anisoB, object.optics.z >= 0.0);
            let tangentAcross = cross(direction, v);
            let bentAniso = cross(tangentAcross, direction);
            let bend = abs(object.optics.z) * clamp(5.0 * roughness, 0.0, 1.0);
            r = reflect(-v, normalize(mix(n, bentAniso, bend)));
        }
        let irradiance = textureSample(irradianceMap, iblSampler, envRotate(bentNormal)).rgb;
        let maxMip = frame.envParams.y;
        let prefiltered = textureSampleLevel(prefilteredMap, iblSampler, envRotate(r), roughness * maxMip).rgb;
        let brdf = textureSample(brdfLut, iblSampler, vec2<f32>(nDotV, roughness)).rg;
        let specular = prefiltered * (kS * brdf.x + brdf.y) * specularOcclusion * energyCompensation; // ADR-1818
        if (LIT_SSR) {
            ssrSurface.normal = n;
            ssrSurface.dir = r;
            ssrSurface.roughness = roughness;
            ssrSurface.weight = (kS * brdf.x + brdf.y) * specularOcclusion * energyCompensation;
            ssrSurface.environment = specular * frame.params.w;
        }
        var ambientDiffuse = kD * irradiance * albedo * visibility;
        if (LIT_TRANSMISSION) {
            ambientDiffuse = ambientDiffuse * keptDiffuse; // ADR-1819
        }
        ambient = (ambientDiffuse + specular) * frame.params.w;
    } else if (LIT_BANDS && frame.bandsSoft2.w > 0.5) {
        // ADR-1151: with no environment map, a scene that authored bands is lit by them (below) and its own
        // lights, not by the constant hemisphere a scene without either gets: a black void stays black.
        ambient = vec3<f32>(0.0);
    } else {
        let sky = vec3<f32>(0.10, 0.12, 0.20);
        let ground = vec3<f32>(0.02, 0.015, 0.03);
        let hemi = mix(ground, sky, bentNormal.y * 0.5 + 0.5);
        var hemiDiffuse = kD * albedo * hemi * visibility;
        if (LIT_TRANSMISSION) {
            hemiDiffuse = hemiDiffuse * keptDiffuse; // ADR-1819
        }
        ambient = (hemiDiffuse + kS * hemi * 0.5 * specularOcclusion) * 0.8;
        // ADR-1882: a scene that asks for no fallback (`environment.fallbackAmbient` false) gets none -- the constant
        // blue hemisphere was the cast in the Moon's shadows (a black sky lights nothing)
        if (frame.bandsSoft2.z > 0.5) {
            ambient = vec3<f32>(0.0);
        }
    }
    // ADR-3461: a lightning flash lights the surroundings from the sky, more on what faces up. Zero with no flash.
    ambient += albedo * (1.0 - metallic) * frame.flashSky.rgb * (0.04 + 0.035 * bentNormal.y) * visibility;
    // ADR-1151: the reflection-only bands. Specular only (a band lights no diffuse term), with the
    // analytic split-sum scale and bias, the same specular occlusion as the IBL, and the anisotropic bend.
    // ADR-1152: across an engraved groove the reflection is smeared (five taps across the lines, the
    // prototype's), and the grooves diffract each band into its spectrum.
    if (LIT_BANDS && frame.bandsSoft2.w > 0.5 && tier < 2u) {
        var rb = reflect(-v, n);
        if (LIT_OPTICS && object.optics.z != 0.0) {
            let direction = select(anisoT, anisoB, object.optics.z >= 0.0);
            let tangentAcross = cross(direction, v);
            let bentAniso = cross(tangentAcross, direction);
            let bend = abs(object.optics.z) * clamp(5.0 * roughness, 0.0, 1.0);
            rb = reflect(-v, normalize(mix(n, bentAniso, bend)));
        }
        var bandLight = vec3<f32>(0.0);
        if (detail.groove > 0.0) {
            let across = detail.groove * 0.22 + alphaR;
            for (var j = -2; j <= 2; j = j + 1) {
                bandLight = bandLight + reflectionBands(normalize(rb + detail.across * (f32(j) * across * 0.5)), alphaR, true);
            }
            bandLight = bandLight * 0.2;
        } else {
            bandLight = reflectionBands(rb, alphaR, true);
        }
        var bandSpec = bandLight * bandEnvBrdf(f0, roughness, nDotV) * specularOcclusion;
        if (detail.grating > 0.0) {
            // d (sin i + sin o) = m lambda, across the grooves only; orders 1..3 of each strip
            let strips = min(u32(frame.bandsInfo.x + 0.5), 4u);
            for (var k = 0u; k < strips; k = k + 1u) {
                if (frame.bands[2u * k + 1u].y <= 0.0) {
                    continue;
                }
                let L = reflectionBandDirection(k, rb);
                let sv = L + v;
                let along = dot(sv, detail.tangent);
                let wAlong = exp(-along * along / (2.0 * 0.06 * 0.06));
                if (wAlong < 0.01 || dot(L, n) < 0.0) {
                    continue;
                }
                let u = abs(dot(sv, detail.across));
                let bandI = reflectionBands(L, 0.0, false);
                for (var m = 1; m <= 3; m = m + 1) {
                    let lambda = detail.spacing * u / f32(m);
                    let inVis = smoothstep(390.0, 430.0, lambda) * (1.0 - smoothstep(660.0, 700.0, lambda));
                    let spectral = max(thinFilmXyzToRgb(thinFilmCmf(lambda)), vec3<f32>(0.0));
                    bandSpec = bandSpec + spectral * (inVis * wAlong * detail.grating * 0.11 / f32(m)) * bandI
                               * specularOcclusion;
                }
            }
        }
        ambient = ambient + bandSpec;
    }
    ambient = ambient * ao * waterDownwelling(worldPos); // ADR-1910: the sky's light came down through the water
    if (LIT_SSR) {
        ssrSurface.weight = ssrSurface.weight * ao; // ADR-1820: the AO the ambient took
        ssrSurface.environment = ssrSurface.environment * ao;
    }

    // Fresnel rim tinted with the emissive colour so glowing objects read as luminous at grazing angles.
    let rim = emissionLane(pow(1.0 - nDotV, 3.0) * emissiveBase * (0.3 * matEmissive.w), ownHue + laneHue,
                           ownGain * laneGain);

    // ADR-207, as on the styled path above: additive, pre-fog, and into the emission target.
    let fx = litWavesAt(worldPos, n, emissive);
    // ADR-230 §6, as on the styled path above: albedo-multiplied, and not into the emission target.
    let skyLit = litAtmosphereGroundAt(worldPos, n) * baseColor.rgb;
    result.color = vec4<f32>(applyFog(direct + ambient + emissive + rim + fx.radiance + skyLit, worldPos), alpha);
    result.normal = n;
    result.roughness = roughness;
    result.emission = emissive + rim + fx.radiance;
    result.bloomWeight = max(result.bloomWeight, fx.bloom);
    if ((fxFlags & 8u) != 0u) { // ADR-703: Bloom Source -- the same sum the colour fogs, pre-fog
        result = fxBloomShare(result, direct + ambient + emissive + rim + fx.radiance + skyLit);
    }
    result.flags = select(1.0, 3.0, dot(result.emission, result.emission) > 1e-6);
    if (alphaMode > 1.5) {
        result.flags = result.flags + 4.0;
    }
    return result;
}
