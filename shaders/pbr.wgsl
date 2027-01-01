// Entity PBR pipeline: the vertex stage from common.wgsl, the shared metallic-roughness shading
// from pbr_shade.wgsl (also used by procedural.wgsl and sdf_raymarch.wgsl). Outputs scene-linear
// HDR radiance plus the auxiliary targets (ADR-035); tone mapping happens in tonemap.wgsl.
//
// Fields (ADR-025) reach this pass only through material programs (ADR-030): the Field op samples
// the frame's FieldBlock, bound here at group 2 (the material group) because the entity group 1
// holds only the ObjectUniforms and (ADR-703) the per-entity effect records. procedural.wgsl and sdf_raymarch.wgsl bind their own copy
// at group(1) @binding(3); each module declares `fieldBlock` exactly once.
//
// `fs_depth` is the depth-only entry the prepass and the shadow passes use: the same vertex stage,
// so the depth it writes matches the lit pass exactly, and no fragment work beyond deciding
// whether the fragment blocks at all -- an alpha cutout for MASK, and an ordered dither against
// alpha for BLEND, which is how a half-transparent caster throws half a shadow (ADR-701).
#include "common.wgsl"
// ADR-138: whether this module's draws are the procedural scatter, which is the share tier
// assignment could actually reach on Glowmere (authored entities are 77% of coverage and the
// terrain can never be demoted). `pbr_shade.wgsl` reads it to pick which tier applies. Every
// includer must define it -- a missing one is a compile error rather than a silent wrong tier.
const kProceduralDraw: bool = false;
// ADR-3377: whether the surface is marched, not made of triangles. Every includer of pbr_shade.wgsl defines it.
const kMarchedDraw: bool = false;
// ADR-155: this draw's rung tier, or 0 (Full) for a path that has no rungs. Defined by
// every includer of pbr_shade.wgsl, so a missing one is a compile error.
fn proceduralRungTier() -> f32 { return 0.0; }
// ADR-1152: no authored micro-geometry on this path (see SurfaceDetail in pbr_shade.wgsl).
fn surfaceDetail() -> SurfaceDetail { return SurfaceDetail(vec3<f32>(0.0), 0.0, vec3<f32>(0.0), 0.0, 0.0, 0.0, 0.0); }
#include "pbr_shade.wgsl"
#include "fields.wgsl"
#include "refraction.wgsl" // ADR-1819
#include "glossy_ssr.wgsl" // ADR-1820
#include "corruption.wgsl" // ADR-1873

@group(2) @binding(8) var<uniform> fieldBlock: FieldBlock;

// ADR-703 (FXL): the per-entity effect records, indexed by `object.fxA.w`. Binding 2 of the entity
// object layout (binding 1 is the skinned path's joint palette, pbr_skinned.wgsl), bound by every
// pipeline that uses that layout -- SceneRenderer's, the skinned renderer's and the meshed SDFs'.
@group(1) @binding(2) var<storage, read> entityFx: array<EntityFx>;

// The entity vertex stage: `vs_main` (common.wgsl) plus the Effect Library's displacement (FXL
// Wave 2 -- Breathing, Organic Pulsation, Motion Smear). The lit pipelines, the depth prepass and
// every shadow view all draw entities with THIS entry, so a swelling owner's depth, shadow and colour
// agree, and its previous-frame position is displaced at the previous frame's time (`windTune.w`,
// which the renderer writes for every draw with a record), so its velocity is right. `fxA.z == 0`
// -- every entity no lane effect touches -- is a uniform branch that runs `vs_main`'s arithmetic
// unchanged.
@vertex
fn vs_entity(in: VertexIn) -> VertexOut {
    var world = meshWorld(in);
    var prevWorld = meshPrevWorld(in);
    if (object.fxA.z != 0.0) {
        let flags = u32(object.fxA.z + 0.5);
        if ((flags & FX_DISPLACE) != 0u) {
            let lanes = fxVertexLanesOf(entityFx[u32(object.fxA.w + 0.5)]);
            let n = normalize((object.normalMatrix * vec4<f32>(in.normal, 0.0)).xyz);
            // Both offsets are taken where the vertex is NOW (so the pattern is the same point of the
            // owner), at this frame's time and at last frame's.
            let off = fxVertexOffset(world.xyz, n, frame.params.x, flags, lanes);
            let offPrev = fxVertexOffset(world.xyz, n, object.windTune.w, flags, lanes);
            world = vec4<f32>(world.xyz + off, world.w);
            prevWorld = vec4<f32>(prevWorld.xyz + offPrev, prevWorld.w);
        }
    }
    // ADR-2124: a Shockwave's fronts through the world push the vertex (a uniform branch: no front, no change)
    if (frame.pulseInfo.x > 0.5) {
        world = vec4<f32>(world.xyz + pulseOffset(world.xyz, false), world.w);
        prevWorld = vec4<f32>(prevWorld.xyz + pulseOffset(prevWorld.xyz, true), prevWorld.w);
    }
    // ADR-1873: the world-space data mosh. A uniform branch: an entity the scene's corruption does not target, or a
    // frame without one, runs the arithmetic above unchanged.
    if (object.corrupt.x > 0.5 && crOn()) {
        let echo = u32(object.corrupt.y + 0.5);
        let c = crDisplace(world.xyz, frame.params.x, echo);
        let cPrev = crDisplace(prevWorld.xyz, frame.corruption1.w, echo);
        var out = meshVertexOut(in, vec4<f32>(c.p, world.w), vec4<f32>(cPrev.p, prevWorld.w));
        out.uv = vec2<f32>(out.uv.x + c.uvShift, out.uv.y);
        return out;
    }
    return meshVertexOut(in, world, prevWorld);
}

// ADR-1873: the corruption's light, darkness and glyphs on a target's surface, read at its undisplaced point.
fn corruptShade(out: SceneOut, in: VertexOut, frontFacing: bool) -> SceneOut {
    var o = out;
    let p0 = (object.model * vec4<f32>(in.localPos, 1.0)).xyz;
    // the wall coordinates' footprint, for the glyphs' antialiasing (taken here, in uniform control flow)
    let duv = max(length(fwidth(p0)), 1e-5);
    let s = crSurface(p0, normalize(in.normal), frame.params.x, duv);
    o.color = vec4<f32>(o.color.rgb * (1.0 - 0.97 * s.darken) + s.emission, o.color.a);
    o.emission = vec4<f32>(o.emission.rgb * (1.0 - s.darken) + s.emission, max(o.emission.a, min(length(s.emission), 1.0)));
    if (!frontFacing && crOn()) {
        // the underside of torn rock: dark, faintly warm -- the inside of the data, not the sky's blue
        o.color = vec4<f32>(o.color.rgb * 0.08 + vec3<f32>(0.012, 0.006, 0.003), o.color.a);
    }
    return o;
}

// ADR-1873: an echo copy keeps only its slipped blocks, and nothing of a target stays inside the opening.
fn corruptEchoDropped(in: VertexOut) -> bool {
    let p0 = (object.model * vec4<f32>(in.localPos, 1.0)).xyz;
    if (object.corrupt.y < 0.5) {
        return crCut(p0);
    }
    return !crEchoKeeps(p0, frame.params.x, u32(object.corrupt.y + 0.5));
}

// Gate C 2: behind a portal's exit wall (scene::Scene::portalClip), where the camera behind the wall looks out; and,
// while there is such a wall, any surface seen from inside the rock (a back face): the camera's lowest rays cross the
// exit plane below the rock's face there and would otherwise see a spur of the wall from the inside, as a dark blob.
fn portalClipped(p: vec3<f32>, frontFacing: bool) -> bool {
    let n = frame.portalClip.xyz;
    return dot(n, n) > 0.0 && (dot(n, p) + frame.portalClip.w < 0.0 || !frontFacing);
}

// The entity's shaded output; the entry points below discard on the effect clip after calling it.
fn entityShade(in: VertexOut, frontFacing: bool) -> SceneOut {
    let screenUv = in.clip.xy * frame.targetSize.zw;
    // ADR-703: this draw's effect lanes, for `shadeSurface` (pbr_shade.wgsl). A uniform branch: an
    // entity no lane effect touches has `fxA.z == 0`, reads no record, and leaves the lanes zero.
    if (object.fxA.z != 0.0) {
        let record = u32(object.fxA.w + 0.5);
        setEntityFxLanes(object.fxA, object.fxB, entityFx[record]);
        if ((u32(object.fxA.z + 0.5) & FX_EXT) != 0u) {
            setEntityFxExt(entityFx[record + 1u]);
        }
    }
    let shaded = shadeSurface(in.worldPos, in.normal, in.uv, frontFacing, vec3<f32>(1.0), vec3<f32>(1.0),
                              materialInstanceZero(in.localPos), screenUv);
    // ADR-376: the tree's own light. Added to both the radiance and the emission target, because
    // an emissive term that reaches the frame but not the AOV is invisible to bloom -- which is
    // most of what makes a conducted pulse read.
    // ADR-903: the entity's emission lane reaches its conducted light as well.
    let energy = emissionLane(treeEnergyAt(in.worldPos), object.emission.y, object.emission.x);
    var out: SceneOut;
    out.color = shaded.color + vec4<f32>(energy, 0.0);
    out.normalRoughness = packNormalRoughness(shaded.normal, shaded.roughness, shaded.flags);
    out.velocity = screenVelocityAt(in.clip, in.prevClip);
    out.emission = vec4<f32>(shaded.emission + energy * max(object.energy2.w, 0.0),
                             shaded.bloomWeight);
    out.ids = packIds(object.ids.x, object.ids.y);
    return out;
}

@fragment
fn fs_main(in: VertexOut, @builtin(front_facing) frontFacing: bool) -> SceneOut {
    var out = entityShade(in, frontFacing);
    if (object.corrupt.x > 0.5) { // ADR-1873: uniform per draw
        out = corruptShade(out, in, frontFacing);
    }
    // Effect Library Wave 2: the clip's discard, last, after every derivative (pbr_shade.wgsl).
    if (fxClipDiscard || (object.corrupt.x > 0.5 && corruptEchoDropped(in)) || portalClipped(in.worldPos, frontFacing)) {
        discard;
    }
    return out;
}

// ADR-1819: an imported glass (KHR_materials_transmission) drawn after the refraction copy, as ADR-1603's refractive
// procedurals are: its shaded colour over what it transmits.
@fragment
fn fs_main_refract(in: VertexOut, @builtin(front_facing) frontFacing: bool) -> SceneOut {
    var out = entityShade(in, frontFacing);
    // A glass (refraction1.w > 0) as glTF defines it; an entity whose material asks for ADR-1603's refraction, as that.
    if (object.refraction1.w > 0.0) {
        out.color = vec4<f32>(refractGlass(out.color.rgb, in.normal, frontFacing, in.worldPos, in.clip.xy), out.color.a);
    } else {
        out.color = vec4<f32>(refractSurface(out.color.rgb, in.normal, frontFacing, in.worldPos, in.clip.xy), out.color.a);
    }
    if (fxClipDiscard || portalClipped(in.worldPos, frontFacing)) {
        discard;
    }
    return out;
}

// ADR-1820: glossy SSR. The SSR-eligible entities drawn again after the refraction copy, additively, with LIT_SSR set:
// the shading stops at the environment reflection (no direct lights), and this adds the screen-space reflection's
// difference from it -- (reflected x weight - environment) x trust -- carried through the fog as the colour was.
// Only the colour target is written (the pipeline masks the rest).
@fragment
fn fs_main_ssr(in: VertexOut, @builtin(front_facing) frontFacing: bool) -> SceneOut {
    var out = entityShade(in, frontFacing);
    var delta = vec3<f32>(0.0);
    let s = ssrSurface;
    let spread = length(fwidth(s.dir)); // ADR-1820: the reflection's turn per pixel (uniform control flow here)
    if (dot(s.weight, s.weight) > 0.0) {
        let reflected = glossySsr(in.worldPos, s.normal, s.dir, s.roughness, spread);
        if (reflected.a > 0.0) {
            let change = (reflected.rgb * s.weight - s.environment) * reflected.a;
            // the fog is affine in the colour: what it does to a difference is its transmittance alone
            delta = applyFog(change, in.worldPos) - applyFog(vec3<f32>(0.0), in.worldPos);
        }
    }
    out.color = vec4<f32>(delta, 0.0);
    if (fxClipDiscard || portalClipped(in.worldPos, frontFacing)) {
        discard;
    }
    return out;
}

// A 4x4 ordered (Bayer) threshold in (0, 1), indexed by the depth target's own pixel.
//
// Ordered rather than hashed, on purpose. A depth map stores one occluder per texel and has
// nowhere to put "half blocked", so the only way a caster can throw a partial shadow is by
// claiming a *fraction of the texels* it covers -- and whichever fraction it claims has to be the
// same every time the same frame is drawn, or an offline render stops reproducing (the project
// checks that by hashing captured frames). A Bayer matrix is a pure function of the texel; a hash
// of the world position is not, once the caster moves. Sixteen levels, which is also the tap count
// of the Poisson disc in shadows.wgsl that averages them back into a smooth term.
fn orderedDither(pixel: vec2<f32>) -> f32 {
    var m = array<u32, 16>(0u, 8u, 2u, 10u, 12u, 4u, 14u, 6u, 3u, 11u, 1u, 9u, 15u, 7u, 13u, 5u);
    let p = vec2<u32>(pixel);
    return (f32(m[(p.y & 3u) * 4u + (p.x & 3u)]) + 0.5) / 16.0;
}

// ADR-3446: false in the see-through layer's depth, which wants the nearest distance of every covering fragment
override DEPTH_DITHER: bool = true;

@fragment
fn fs_depth(in: VertexOut, @builtin(front_facing) frontFacing: bool) {
    depthPrepassClip(in, frontFacing);
}

// ADR-1813: the depth prepass with GTAO on also writes the surface's normal -- the interpolated vertex normal the lit
// pass shades with, turned to face the camera -- and the axial view depth it was written at, so GTAO can tell its own
// pixels from those a later depth-only draw (a procedural, a raymarched SDF) covered. The same clip and alpha test as
// `fs_depth`, so the two prepass variants keep exactly the same pixels.
@fragment
fn fs_depth_normal(in: VertexOut, @builtin(front_facing) frontFacing: bool) -> @location(0) vec4<f32> {
    depthPrepassClip(in, frontFacing);
    var n = normalize(in.normal);
    if (!frontFacing) {
        n = -n;
    }
    let axial = dot(in.worldPos - frame.cameraPos.xyz, frame.cameraForward.xyz);
    return vec4<f32>(octEncode(n), axial, 1.0);
}

// The prepass's discards: an effect's clip, the alpha mask and blended surfaces' stochastic coverage.
fn depthPrepassClip(in: VertexOut, frontFacing: bool) {
    // Effect Library Wave 2 (FXL): a dissolving or growing owner's clip, the same test the lit pass
    // makes, so the prepass and every shadow map lose what the colour loses. Decided here (the gate
    // is uniform per draw), discarded at the end, after the alpha test's texture sample: see
    // `fxClipDiscard` in pbr_shade.wgsl for why a discard may not precede a derivative.
    var clipped = (object.corrupt.x > 0.5 && corruptEchoDropped(in)) || portalClipped(in.worldPos, frontFacing); // ADR-1873, Gate C 2
    if (object.fxA.z != 0.0 && (u32(object.fxA.z + 0.5) & FX_CLIP) != 0u) {
        setEntityFxLanes(object.fxA, object.fxB, entityFx[u32(object.fxA.w + 0.5)]);
        clipped = clipped || fxClipped(in.worldPos);
    }
    let alphaMode = object.flags.x;
    let texMask = u32(object.flags.w + 0.5);
    var alpha = object.baseColor.a;
    // Uniform control flow, which `textureSample` requires: both conditions read the object
    // uniform, so every fragment of a draw takes the same branch.
    if (alphaMode > 0.5 && (texMask & 1u) != 0u) {
        alpha = alpha * textureSample(baseColorTex, materialSampler, in.uv).a;
    }
    if (alphaMode > 0.5 && alphaMode < 1.5) {
        if (alpha < object.flags.y) {
            discard;
        }
    } else if (alphaMode > 1.5) {
        // BLEND, and this arm is the whole of the second half of the abduction defect. Without it
        // a blended surface writes depth like an opaque one -- and `SceneRenderer` compensated by
        // not making it a caster at all, so ADR-385's fade lost its shadow on the FIRST frame its
        // opacity fell below 1, a full second before the body itself was gone. Stochastic
        // transparency instead: the caster claims `alpha` of the depth texels it covers, so the
        // term the PCF disc averages falls with the body rather than switching off ahead of it. At
        // alpha 1 nothing is discarded and the shadow is the opaque one; at 0 everything is and
        // there is no shadow left to pop.
        if (alpha <= 1.0 / 512.0 || (DEPTH_DITHER && orderedDither(in.clip.xy) >= alpha)) {
            discard;
        }
    }
    if (clipped) {
        discard;
    }
}
