// Shadow maps, screen-space contact shadows and the ambient-occlusion fetch (ADR-033/034).
// Split out of lighting.wgsl in ADR-087 so that the half-resolution shadow-mask pass
// (shaders/shadow_mask.wgsl) can compute exactly the terms the lit pass would have computed,
// instead of a second implementation that drifts from it.
//
// Include after common.wgsl and never on its own: it uses `frame`, `octDecode` and `PI` from
// there, and the include directive does not de-duplicate.
//
// Group 0 (the frame group) bindings declared here:
//   1  sceneLights       storage   the packed scene lights (directional first, then local)
//   2  clusterLights     storage   froxel light lists: counts, then a fixed-size index block each
//   3  shadowBlock       uniform   the shadow view matrices and their biases
//   4  shadowAtlas       texture   depth_2d_array, one layer per cascade / spot map
//   5  shadowSampler     sampler   comparison, linear
//   6  aoTexture         texture   rg = octahedral bent normal, b = visibility, a = view depth
//   7  sceneLinearDepth  texture   R32F view-space depth of the prepass (contact shadows)
//   11 shadowMaskTexture texture   rgb = up to three directional lights' shadow-map visibility,
//                                    a = the view depth each was computed at (ADR-087)

const LIGHT_DIRECTIONAL: f32 = 0.0;
const LIGHT_POINT: f32 = 1.0;
const LIGHT_SPOT: f32 = 2.0;
const LIGHT_RECT: f32 = 3.0;
const LIGHT_DISK: f32 = 4.0;
const LIGHT_TUBE: f32 = 5.0;
const LIGHT_SPHERE: f32 = 6.0;

const FLAG_CASTS_SHADOW: u32 = 1u;
const FLAG_CASCADED: u32 = 2u;
const FLAG_AREA: u32 = 4u;
const FLAG_CUBE: u32 = 8u;
const FLAG_AIMED_FLASH: u32 = 16u; // ADR-3461: one view aimed down from a flash; lit outside it

// Which of the six faces around a light a direction falls in: +X, -X, +Y, -Y, +Z, -Z. The same test
// as `rendering::pointShadowFace`, and it has to stay the same one -- the C++ builds the views in
// this order and nothing else ties them together.
fn cubeFace(fromLight: vec3<f32>) -> u32 {
    let a = abs(fromLight);
    if (a.x >= a.y && a.x >= a.z) {
        return select(1u, 0u, fromLight.x > 0.0);
    }
    if (a.y >= a.z) {
        return select(3u, 2u, fromLight.y > 0.0);
    }
    return select(5u, 4u, fromLight.z > 0.0);
}

const MAX_LIGHTS_PER_CLUSTER: u32 = 64u; // = rendering::kMaxLightsPerCluster (ADR-2219)

struct GpuLight {
    positionType: vec4<f32>,   // xyz = world position, w = type code
    directionRange: vec4<f32>, // xyz = direction the light travels, w = range (0 = infinite)
    colorIntensity: vec4<f32>, // rgb = colour * temperature * intensity, w = influence radius
    cone: vec4<f32>,           // x = cos(outer), y = 1 / (cos(inner) - cos(outer)), z = shadow view, w = flags
    sizeSoft: vec4<f32>,       // x = width, y = height, z = radius, w = softness
    up: vec4<f32>,             // xyz = emitter up axis, w = shadow strength
    tangent: vec4<f32>,        // xyz = emitter right axis, w = contact-shadow strength
    extra: vec4<f32>,          // x = diffuse only, y = specular only, z = volumetric, w = shadow bias (world)
};

struct ShadowViewGpu {
    viewProj: mat4x4<f32>,
    params: vec4<f32>, // x = texel world size, y = depth bias, z = 1 when a cascade, w = far distance
};

struct ShadowUniforms {
    views: array<ShadowViewGpu, 10>,
    info: vec4<f32>,   // x = atlas resolution, y = cascade count, z = PCF taps, w = 1 when PCSS is on
    splits: vec4<f32>, // cascade far distances in view depth
    info2: vec4<f32>,  // x = PCSS blocker-search taps (ADR-227); yzw unused
};

@group(0) @binding(1) var<storage, read> sceneLights: array<GpuLight>;
@group(0) @binding(2) var<storage, read> clusterLights: array<u32>;
@group(0) @binding(3) var<uniform> shadowBlock: ShadowUniforms;
@group(0) @binding(4) var shadowAtlas: texture_depth_2d_array;
@group(0) @binding(5) var shadowSampler: sampler_comparison;
@group(0) @binding(6) var aoTexture: texture_2d<f32>;
@group(0) @binding(7) var sceneLinearDepth: texture_2d<f32>;
// ADR-087: the half-resolution screen-space shadow mask. rgb = the combined visibility (cascade
// lookup and contact march, already minned) of directional lights 0, 1 and 2; a = the view depth
// the mask texel was computed at, which is what the bilateral upsample weighs against. Bound to a
// 1x1 white stand-in when the mask is off, so the binding is always valid.
@group(0) @binding(11) var shadowMaskTexture: texture_2d<f32>;

// A rotated Poisson disc: sixteen well-spread points, rotated per pixel so the PCF footprint
// becomes fine dither instead of a visible pattern.
fn poissonDisc(i: u32) -> vec2<f32> {
    var points = array<vec2<f32>, 16>(
        vec2<f32>(-0.94201624, -0.39906216), vec2<f32>(0.94558609, -0.76890725),
        vec2<f32>(-0.09418410, -0.92938870), vec2<f32>(0.34495938, 0.29387760),
        vec2<f32>(-0.91588581, 0.45771432),  vec2<f32>(-0.81544232, -0.87912464),
        vec2<f32>(-0.38277543, 0.27676845),  vec2<f32>(0.97484398, 0.75648379),
        vec2<f32>(0.44323325, -0.97511554),  vec2<f32>(0.53742981, -0.47373420),
        vec2<f32>(-0.26496911, -0.41893023), vec2<f32>(0.79197514, 0.19090188),
        vec2<f32>(-0.24188840, 0.99706507),  vec2<f32>(-0.81409955, 0.91437590),
        vec2<f32>(0.19984126, 0.78641367),   vec2<f32>(0.14383161, -0.14100790));
    return points[i % 16u];
}

// Interleaved gradient noise (Jimenez 2014): deterministic in the pixel and the frame index, so
// two renders of the same frame agree exactly.
fn gradientNoise(pixel: vec2<f32>) -> f32 {
    return fract(52.9829189 * fract(dot(pixel, vec2<f32>(0.06711056, 0.00583715))));
}

// ---- ambient occlusion ---------------------------------------------------------------------------

struct AoSample {
    visibility: f32,
    bentNormal: vec3<f32>,
};

// Depth-aware (bilateral) upsample of the half-resolution AO target: the four nearest AO texels
// weighted by how well their own view depth agrees with this fragment's, which keeps the
// occlusion from bleeding across silhouettes.
fn sampleAmbientOcclusion(screenUv: vec2<f32>, viewDepth: f32, normal: vec3<f32>) -> AoSample {
    var out: AoSample;
    out.visibility = 1.0;
    out.bentNormal = normal;
    if (frame.aoParams.y < 0.5) {
        return out;
    }
    let size = frame.aoParams.zw;
    // Plain bilinear placement, and it was checked rather than assumed. A mask texel's centre falls
    // exactly between two full-resolution texels and the pass has to pick one of them, so its
    // sample arguably sits a quarter of a mask texel off where a bilinear filter puts it. Shifting
    // the lookup a quarter texel to compensate measured *worse* in both directions -- 14.7% and
    // 15.2% of the frame differing from the unmasked reference against 8.4% unshifted -- so the
    // reasoning is wrong somewhere and the number is what stands.
    let coord = screenUv * size - vec2<f32>(0.5);
    let base = floor(coord);
    let f = coord - base;
    var totalWeight = 0.0;
    var visibility = 0.0;
    var bent = vec3<f32>(0.0);
    for (var i = 0u; i < 4u; i = i + 1u) {
        let offset = vec2<f32>(f32(i & 1u), f32((i >> 1u) & 1u));
        let texel = clamp(base + offset, vec2<f32>(0.0), size - vec2<f32>(1.0));
        let sample = textureLoad(aoTexture, vec2<i32>(texel), 0);
        let bilinear = abs((1.0 - offset.x) - f.x) * abs((1.0 - offset.y) - f.y);
        // Depth agreement: a relative tolerance so the filter behaves the same near and far.
        let dz = abs(sample.a - viewDepth) / max(viewDepth, 0.05);
        let weight = bilinear * exp(-dz * 24.0) + 1e-5;
        visibility = visibility + sample.b * weight;
        bent = bent + octDecode(sample.rg) * weight;
        totalWeight = totalWeight + weight;
    }
    if (totalWeight <= 0.0) {
        return out;
    }
    out.visibility = clamp(visibility / totalWeight, 0.0, 1.0);
    let n = bent / totalWeight;
    if (dot(n, n) > 1e-6) {
        out.bentNormal = normalize(n);
    }
    // ADR-1951: the distance fade takes the bend out with the occlusion. The pass's bent normal starts from the normal
    // it rebuilds from depth, so even unoccluded it is the depth's facet (a slab riser's crease), not this surface's
    // shading normal; faded, the shading normal is used. Off (end <= start) changes nothing.
    if (frame.aoFade.y > frame.aoFade.x) {
        let t = clamp((viewDepth - frame.aoFade.x) / (frame.aoFade.y - frame.aoFade.x), 0.0, 1.0);
        out.bentNormal = normalize(mix(out.bentNormal, normal, t * t * (3.0 - 2.0 * t)));
    }
    return out;
}

// ---- shadow maps ---------------------------------------------------------------------------------

// Which cascade covers this view depth. Cascades are ordered near to far.
fn cascadeFor(viewDepth: f32, count: u32) -> u32 {
    var index = count - 1u;
    for (var i = 0u; i < count; i = i + 1u) {
        if (viewDepth <= shadowBlock.splits[i]) {
            index = i;
            break;
        }
    }
    return index;
}

struct ShadowLookup {
    uv: vec2<f32>,
    depth: f32,
    valid: bool,
};

fn shadowLookup(view: u32, worldPos: vec3<f32>) -> ShadowLookup {
    var out: ShadowLookup;
    out.valid = false;
    out.uv = vec2<f32>(0.0);
    out.depth = 0.0;
    let clip = shadowBlock.views[view].viewProj * vec4<f32>(worldPos, 1.0);
    if (clip.w <= 0.0) {
        return out;
    }
    let ndc = clip.xyz / clip.w;
    if (any(abs(ndc.xy) > vec2<f32>(1.0)) || ndc.z < 0.0 || ndc.z > 1.0) {
        return out;
    }
    out.uv = vec2<f32>(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    out.depth = ndc.z;
    out.valid = true;
    return out;
}

// Percentage-closer filtering over a rotated Poisson disc.
//
// The disc has sixteen points, so a seventeenth tap would land on the first one again. Past
// sixteen the disc is rotated a further half of its own angular spacing per revolution, which puts
// the second sixteen between the first sixteen instead of on top of them. That matters only to the
// shadow-mask pass (ADR-087), which runs at a quarter of the pixels and spends the difference on
// taps: a twelve-tap estimate quantises visibility to twelve levels, and at full resolution the
// per-pixel rotation dithers those levels into invisibility while at half resolution it does not,
// which reads as soft parallel bands across an open penumbra.
fn pcf(view: u32, uv: vec2<f32>, depth: f32, radiusTexels: f32, taps: u32, rotation: f32) -> f32 {
    let texel = 1.0 / max(shadowBlock.info.x, 1.0);
    var sum = 0.0;
    let n = max(taps, 1u);
    for (var i = 0u; i < n; i = i + 1u) {
        let angle = rotation + f32(i / 16u) * 0.19634954; // half of 2*pi/16
        let c = cos(angle);
        let s = sin(angle);
        let p = poissonDisc(i);
        let rotated = vec2<f32>(p.x * c - p.y * s, p.x * s + p.y * c) * radiusTexels * texel;
        sum = sum + textureSampleCompareLevel(shadowAtlas, shadowSampler, uv + rotated, view, depth);
    }
    return sum / f32(n);
}

// Percentage-closer soft shadows (Fernando 2005): find the average blocker, widen the filter with
// it, so a large emitter reads as a large emitter. Reserved for the key light.
fn pcss(view: u32, uv: vec2<f32>, depth: f32, softness: f32, taps: u32, blockerTaps: u32,
        rotation: f32) -> f32 {
    let resolution = max(shadowBlock.info.x, 1.0);
    let texel = 1.0 / resolution;
    let searchRadius = clamp(softness * 6.0, 1.0, 24.0);
    let c = cos(rotation);
    let s = sin(rotation);
    var blockerSum = 0.0;
    var blockerCount = 0.0;
    // Its own budget (ADR-227). The search is uninterpolated `textureLoad`s over a fixed radius and
    // the filter is hardware comparison samples over a radius the search chose, so they are two
    // costs and two pictures: ADR-111 measured the search as the largest single contributor to the
    // shadow mask's residual, and the tiers have always wanted to spend differently on them.
    let search = min(blockerTaps, 32u);
    for (var i = 0u; i < search; i = i + 1u) {
        let searchAngle = rotation + f32(i / 16u) * 0.19634954;
        let sc = cos(searchAngle);
        let ss = sin(searchAngle);
        let p = poissonDisc(i);
        let rotated = vec2<f32>(p.x * sc - p.y * ss, p.x * ss + p.y * sc) * searchRadius * texel;
        let coord = clamp(uv + rotated, vec2<f32>(0.0), vec2<f32>(1.0)) * resolution;
        let sampled = textureLoad(shadowAtlas, vec2<i32>(coord), i32(view), 0);
        if (sampled < depth) {
            blockerSum = blockerSum + sampled;
            blockerCount = blockerCount + 1.0;
        }
    }
    if (blockerCount < 0.5) {
        return 1.0;
    }
    let blocker = blockerSum / blockerCount;
    // Penumbra grows with the ratio of receiver-to-blocker distance, in normalised depth.
    let penumbra = clamp((depth - blocker) / max(blocker, 1e-4), 0.0, 1.0);
    let radius = clamp(penumbra * searchRadius * 12.0, 1.0, 24.0);
    return pcf(view, uv, depth, radius, taps, rotation);
}

// The shadow term of one light. `bias` is applied along the surface normal (normal-offset) before
// the projection, plus a slope-scaled constant in normalised depth.
// How much of a cascade's depth extent is spent fading into the next one.
const CASCADE_BLEND: f32 = 0.12;

// ADR-112: how much of the *whole* shadowed range is spent fading out at its far end.
//
// Past the last cascade there is no shadow map, so `shadowLookup` reports the lookup invalid and
// the fragment reads as fully lit. That has always been a step, and it has always been there; it
// was invisible only because the range used to be three scene radii, which put the step somewhere
// behind the far plane. ADR-112 shortens the range until the coarsest texel can resolve something,
// which moves the step into the picture -- so the step has to stop being a step.
//
// The fade is eased (t * t) rather than linear so that it begins imperceptibly and finishes
// quickly: a linear ramp is a visible gradient across a large part of the last cascade, which reads
// as fog that only shadows have.
const SHADOW_RANGE_FADE: f32 = 0.18;

// The near edge of cascade `index`, in view depth. Cascade 0 starts at the camera.
//
// The index is stepped down through a guarded `select` rather than indexed as `index - 1u`,
// because WGSL evaluates both arms of a `select` and `0u - 1u` would index a vec4 at four
// billion.
fn cascadeNear(index: u32) -> f32 {
    let previous = select(0u, index - 1u, index > 0u);
    return select(0.0, shadowBlock.splits[previous], index > 0u);
}

// ADR-3376: how far, in texels, a cascade lookup is pushed off the surface.
//
// The depth bias already clears `2 * (1 + slope)` texels of depth along the light. A filter that
// reaches `reach` texels to the side of a plane meets it `reach * steepness` texels nearer the light,
// so the push has only the difference to make good, and `nDotL` turns that depth into a distance
// along the normal. Adding a full push to a full bias, as this did, lifts the point past whatever
// casts the shadow: at a far cascade's 8 cm texel that was half a metre, and the shadows of small
// things were gone until the camera came near.
//
// The floor of one texel is for what a plane does not describe: a vertex normal that is not the
// facet's, and a facet that is not its neighbour's. `most` is the old push; this never exceeds it.
//
// Only where the including file sets `kCloseCasters`, which the mask passes do. It is a constant and not a value of the frame
// because code that is only skipped still costs the lit pass: 0.7 ms at 1080p for this and the second look below.
const CASCADE_PUSH_FLOOR: f32 = 1.0;

fn cascadePush(nDotL: f32, filterRadius: f32) -> f32 {
    let steepness = tan(acos(clamp(nDotL, 0.02, 1.0)));
    let most = (1.0 + 2.0 * (1.0 - nDotL)) * 1.4;
    let reach = filterRadius + 0.7; // the disc, and the comparison sampler's own footprint
    let missing = (reach * steepness - 2.0 * (1.0 + min(steepness, 4.0))) * nDotL;
    return clamp(missing, CASCADE_PUSH_FLOOR, most);
}

// The visibility one shadow view reports for a point. Split out of `shadowFactor` so that a
// cascade transition can be crossfaded by evaluating two of them.
fn shadowVisibility(view: u32, light: GpuLight, worldPos: vec3<f32>, normal: vec3<f32>,
                    toLight: vec3<f32>, cascaded: bool, rotation: f32, taps: u32) -> f32 {
    if (view >= 10u) {
        return 1.0;
    }
    let nDotL = clamp(dot(normal, toLight), 0.0, 1.0);
    var texelWorld = shadowBlock.views[view].params.x;
    // ADR-1906: a perspective view (a spot, a cube face) stores hyperbolic depth, and its texel grows with distance.
    // The receiver's own light-space distance sets both: the texel there (not at the far plane), and the world bias
    // converted into that depth's slope, d(ndc)/dz = f n / ((f - n) z^2), instead of a constant over the range.
    let perspective = shadowBlock.views[view].params.z < 0.0;
    var biasScale = 1.0;
    if (perspective) {
        let n = -shadowBlock.views[view].params.z;
        let f = shadowBlock.views[view].params.w;
        // a perspective projection's clip w is the view-space depth
        let zr = clamp((shadowBlock.views[view].viewProj * vec4<f32>(worldPos, 1.0)).w, n, f);
        texelWorld = texelWorld * zr / f;
        // the uniform's bias is worldBias / (f - n) with the far texel; rescale it to the receiver's texel and the
        // depth's local slope
        let worldBias = texelWorld * 2.0 + 0.005;
        biasScale = (worldBias * f * n / ((f - n) * zr * zr)) / max(shadowBlock.views[view].params.y, 1e-12);
    }
    // Normal offset: push the sample point off the surface by a texel, more at grazing angles,
    // plus whatever the light asked for in world units (`PunctualLight::shadowBias`).
    var offset = normal * (texelWorld * (1.0 + 2.0 * (1.0 - nDotL)) * 1.4 + light.extra.w);
    if (kCloseCasters && cascaded) {
        offset = normal * (texelWorld * cascadePush(nDotL, max(light.sizeSoft.w, 0.2) * 1.5) + light.extra.w);
    }
    let lookup = shadowLookup(view, worldPos + offset);
    if (!lookup.valid) {
        return 1.0;
    }
    // Slope-scaled constant bias on top.
    let slope = clamp(tan(acos(clamp(nDotL, 0.02, 1.0))), 0.0, 4.0);
    let depth = lookup.depth - shadowBlock.views[view].params.y * biasScale * (1.0 + slope);
    if (shadowBlock.info.w > 0.5 && cascaded) {
        return pcss(view, lookup.uv, depth, max(light.sizeSoft.w, 0.05), taps, shadowBlockerTaps(),
                    rotation);
    }
    return pcf(view, lookup.uv, depth, max(light.sizeSoft.w, 0.2) * 1.5, taps, rotation);
}

// The tap count a shading pass uses: whatever the tier asked for.
fn shadowTaps() -> u32 {
    return u32(clamp(shadowBlock.info.z, 1.0, 32.0));
}

// The PCSS blocker search's own budget (ADR-227). Clamped exactly as `shadowTaps` is, and for the
// same reason: one meaning for the number in both layers. A fallback here -- "0 means take the
// filter's count" -- was written and removed, because it gave 0 a second meaning that the C++,
// which clamps to 1..32 before writing, can never produce; two readings of one lane in two layers
// is how `info.z` came to serve two tap counts in the first place.
fn shadowBlockerTaps() -> u32 {
    return u32(clamp(shadowBlock.info2.x, 1.0, 32.0));
}

// ADR-3461: a flash's one view covers a wide cone below it. Its shadows fade out toward the cone's edge, so that the
// edge of the map is not a line on the ground.
fn aimedFlashFade(view: u32, worldPos: vec3<f32>, visibility: f32) -> f32 {
    let clip = shadowBlock.views[view].viewProj * vec4<f32>(worldPos, 1.0);
    if (clip.w <= 0.0) {
        return 1.0;
    }
    return mix(visibility, 1.0, smoothstep(0.7, 0.98, length(clip.xy / clip.w)));
}

fn shadowFactor(light: GpuLight, worldPos: vec3<f32>, normal: vec3<f32>, toLight: vec3<f32>,
                viewDepth: f32, rotation: f32, taps: u32) -> f32 {
    let flags = u32(light.cone.w + 0.5);
    if ((flags & FLAG_CASTS_SHADOW) == 0u) {
        return 1.0;
    }
    let base = u32(max(light.cone.z, 0.0));
    let cascaded = (flags & FLAG_CASCADED) != 0u;
    var visibility: f32;
    if (cascaded) {
        let count = u32(max(shadowBlock.info.y, 1.0));
        let index = cascadeFor(viewDepth, count);
        visibility = shadowVisibility(base + index, light, worldPos, normal, toLight, true, rotation, taps);

        // Crossfade the last slice of a cascade into the one behind it. Two cascades differ in
        // texel size, in normal offset (which is derived from that texel size) and in bias, so a
        // hard switch puts a discontinuity in the shadow exactly at the split plane -- a seam that
        // sweeps across the ground as the camera dollies, which is what reads as shadow popping.
        //
        // The second lookup is only taken inside the band, so the common pixel pays nothing.
        let far = shadowBlock.splits[index];
        let band = (far - cascadeNear(index)) * CASCADE_BLEND;
        if (index + 1u < count && band > 1e-4 && viewDepth > far - band) {
            let t = clamp((viewDepth - (far - band)) / band, 0.0, 1.0);
            let next = shadowVisibility(base + index + 1u, light, worldPos, normal, toLight, true,
                                        rotation, taps);
            visibility = mix(visibility, next, t);
        }

        // ADR-112: and fade the whole thing out at the end of the range, where there is no next
        // cascade to fade into.
        let lastSplit = shadowBlock.splits[count - 1u];
        let fadeBand = lastSplit * SHADOW_RANGE_FADE;
        if (fadeBand > 1e-4 && viewDepth > lastSplit - fadeBand) {
            let t = clamp((viewDepth - (lastSplit - fadeBand)) / fadeBand, 0.0, 1.0);
            visibility = mix(visibility, 1.0, t * t);
        }
    } else if ((flags & FLAG_CUBE) != 0u) {
        // A light with no single direction: six views, and the fragment picks the one it is in.
        let face = cubeFace(worldPos - light.positionType.xyz);
        visibility = shadowVisibility(base + face, light, worldPos, normal, toLight, false, rotation, taps);
    } else {
        visibility = shadowVisibility(base, light, worldPos, normal, toLight, false, rotation, taps);
        if ((flags & FLAG_AIMED_FLASH) != 0u) {
            visibility = aimedFlashFade(base, worldPos, visibility);
        }
    }
    return mix(1.0, visibility, clamp(light.up.w, 0.0, 1.0));
}

// ---- ADR-3376: the second look ---------------------------------------------------------------------
//
// For what the bias above steps over. However it is divided, a bias that keeps a surface from shading itself also loses every
// caster nearer than itself, and it is measured in texels: a far cascade loses casters that the next one in still sees, so
// their shadows appeared as the camera came closer. This look uses about half that bias. A lit surface then does shade
// itself, but never by more than half: the texels it meets lie on both sides of it. A caster covers the whole of the filter.
// So only cover past one half counts, and it is scaled so that it is never more than the cover itself: a penumbra is left
// as it was.
//
// In functions of its own, which only the mask passes call (shadow_mask.wgsl).
const CLOSE_CASTER_TAPS: u32 = 6u;

fn closeCasters(view: u32, light: GpuLight, worldPos: vec3<f32>, normal: vec3<f32>, toLight: vec3<f32>,
                rotation: f32) -> f32 {
    if (view >= 8u) {
        return 1.0;
    }
    let texelWorld = shadowBlock.views[view].params.x;
    let lookup = shadowLookup(view, worldPos + normal * (texelWorld * 0.5 + light.extra.w));
    if (!lookup.valid) {
        return 1.0;
    }
    // `params.y` is `2 * texel + 5 mm` in normalised depth (`reportView`); the bias here is `(1 + slope) * texel + 5 mm`.
    let slope = min(tan(acos(clamp(dot(normal, toLight), 0.02, 1.0))), 4.0);
    let depth = lookup.depth - shadowBlock.views[view].params.y * (texelWorld * (1.0 + slope) + 0.005) /
                                   (texelWorld * 2.0 + 0.005);
    // The middle of the filter first. It is clear of the surface itself under this bias too, so on open lit ground, which
    // is most of a picture, the look ends here.
    let size = shadowBlock.info.x;
    let middle = textureLoad(shadowAtlas, vec2<i32>(clamp(lookup.uv, vec2<f32>(0.0), vec2<f32>(0.9999)) * size), i32(view), 0);
    if (middle >= depth) {
        return 1.0;
    }
    let cover = 1.0 - pcf(view, lookup.uv, depth, max(light.sizeSoft.w, 0.2) * 1.5, CLOSE_CASTER_TAPS, rotation);
    return 1.0 - clamp(cover * 2.0 - 1.0, 0.0, 1.0);
}

// The second look of one light at a fragment, over the cascades `shadowFactor` reads and blended as they are there. 1 for a
// light without cascades. The nearest cascade takes it as well: without it there, the shadow of a thing that stands close to a
// surface was dark in the second cascade and faded as the camera came near enough for the first.
fn closeCasterFactor(light: GpuLight, worldPos: vec3<f32>, normal: vec3<f32>, toLight: vec3<f32>, viewDepth: f32,
                     rotation: f32) -> f32 {
    let flags = u32(light.cone.w + 0.5);
    if ((flags & FLAG_CASTS_SHADOW) == 0u || (flags & FLAG_CASCADED) == 0u) {
        return 1.0;
    }
    let base = u32(max(light.cone.z, 0.0));
    let count = u32(max(shadowBlock.info.y, 1.0));
    let index = cascadeFor(viewDepth, count);
    let far = shadowBlock.splits[index];
    let band = (far - cascadeNear(index)) * CASCADE_BLEND;
    let blends = index + 1u < count && band > 1e-4 && viewDepth > far - band;
    var visibility = closeCasters(base + index, light, worldPos, normal, toLight, rotation);
    if (blends) {
        let next = closeCasters(base + index + 1u, light, worldPos, normal, toLight, rotation);
        visibility = mix(visibility, next, clamp((viewDepth - (far - band)) / band, 0.0, 1.0));
    }
    let lastSplit = shadowBlock.splits[count - 1u];
    let fadeBand = lastSplit * SHADOW_RANGE_FADE;
    if (fadeBand > 1e-4 && viewDepth > lastSplit - fadeBand) {
        let t = clamp((viewDepth - (lastSplit - fadeBand)) / fadeBand, 0.0, 1.0);
        visibility = mix(visibility, 1.0, t * t);
    }
    return mix(1.0, visibility, clamp(light.up.w, 0.0, 1.0));
}

// ---- screen-space contact shadows ------------------------------------------------------------------

// ADR-3377: `true` in a render and in a still, which `gpu::ShaderLibrary::forRenders` compiles; `false` in the live view.
// What it guards costs the lit pass more than a millisecond at 1080p wherever it stands in the shader, taken or not.
const kForRender: bool = false;

// The normal of the triangle the fragment is on, towards the eye. Zero where there is none: a surface that is marched.
var<private> triangleNormal: vec3<f32>;

// How much of the contact march to believe on this triangle, 0..1. A coarse mesh with smooth normals is lit on triangles
// that are turned away from the light. From there the march goes into the triangle's own body and meets it at once, so the
// lit side ends in dark teeth along the mesh's edges. The triangle is measured against the normal it is lit by, not alone:
// on flat ground the two are the same, and a low light keeps its contact shadows there.
fn contactFacing(facet: vec3<f32>, normal: vec3<f32>, toLight: vec3<f32>) -> f32 {
    if (dot(facet, facet) < 0.5) {
        return 1.0;
    }
    return smoothstep(0.0, 0.5, dot(facet, toLight) / max(dot(normal, toLight), 1e-3));
}

// How high the surface that the depth buffer holds at `texel` stands above the plane of this fragment's own triangle. The
// buffer has one depth for a whole pixel, so the height is taken at that pixel's centre and not where the march is.
fn heightOverOwnPlane(texel: vec2<i32>, sampled: f32, worldPos: vec3<f32>, normal: vec3<f32>, screenUv: vec2<f32>,
                      viewDepth: f32) -> f32 {
    let plane = select(normal, triangleNormal, dot(triangleNormal, triangleNormal) > 0.5);
    let apart = (vec2<f32>(texel) + vec2<f32>(0.5)) * frame.targetSize.zw - screenUv;
    let along = (worldPos - frame.cameraPos.xyz) / viewDepth +
                frame.cameraRight.xyz * (2.0 * apart.x * frame.cameraRight.w) -
                frame.cameraUp.xyz * (2.0 * apart.y * frame.cameraUp.w);
    return dot(frame.cameraPos.xyz + along * sampled - worldPos, plane);
}

// A short march through the depth buffer towards the light. This is what makes small parts sit
// against each other, which a cascade fitted to the whole frustum always misses.
fn contactShadow(worldPos: vec3<f32>, normal: vec3<f32>, toLight: vec3<f32>, screenUv: vec2<f32>,
                 viewDepth: f32, jitter: f32) -> f32 {
    let steps = u32(clamp(frame.shadowParams.z, 0.0, 32.0));
    if (steps == 0u) {
        return 1.0;
    }
    // The ray scales with distance so the effect keeps a constant screen size, and starts a little
    // off the surface so a grazing light does not shadow the surface with itself.
    let rayLength = frame.shadowParams.w * max(viewDepth * 0.05, 0.25);
    let stepSize = rayLength / f32(steps);
    // What counts as an occluder: anything between a quarter of a step and the ray's own length in
    // front of the marched point. Beyond that the depth buffer is showing unrelated geometry.
    let minDelta = stepSize * 0.25;
    let thickness = max(rayLength, stepSize * 12.0);
    let origin = worldPos + normal * stepSize * 0.5;
    var occlusion = 0.0;
    for (var i = 1u; i <= steps; i = i + 1u) {
        let t = (f32(i) - jitter) * stepSize;
        let p = origin + toLight * t;
        let clip = frame.viewProj * vec4<f32>(p, 1.0);
        if (clip.w <= 0.0) {
            break;
        }
        let ndc = clip.xyz / clip.w;
        if (any(abs(ndc.xy) > vec2<f32>(1.0))) {
            break;
        }
        let uv = vec2<f32>(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
        let texel = vec2<i32>(uv * frame.targetSize.xy);
        let sampled = textureLoad(sceneLinearDepth, texel, 0).r;
        let rayDepth = dot(p - frame.cameraPos.xyz, frame.cameraForward.xyz);
        let delta = rayDepth - sampled;
        if (delta > minDelta && delta < thickness) {
            if (kForRender && heightOverOwnPlane(texel, sampled, worldPos, normal, screenUv, viewDepth) < minDelta) {
                continue; // the surface itself
            }
            // Fade the last steps so the shadow ends in a gradient, not an edge.
            occlusion = clamp(2.0 - 2.0 * f32(i) / f32(steps), 0.0, 1.0);
            break;
        }
    }
    return 1.0 - occlusion;
}

// ---- the half-resolution shadow mask (ADR-087) --------------------------------------------------

// Which mask channel a directional light's index reads. Written as nested selects rather than a
// dynamic vector index because the slot is small, known to be 0..2, and this compiles to two
// selects instead of a scratch-memory round trip.
fn maskChannel(s: vec4<f32>, slot: u32) -> f32 {
    return select(select(s.b, s.g, slot == 1u), s.r, slot == 0u);
}

struct MaskSample {
    visibility: f32,
    valid: bool,     // false = no mask texel describes this surface; shade it at full resolution
};

// Depth-aware (bilateral) upsample of the half-resolution mask, the same four-tap filter the AO
// fetch uses, plus two things AO does not need:
//
//  * a nearest-depth fallback, so a fragment whose bilinear footprint straddles a silhouette takes
//    the one tap that is on its own surface rather than a blurred average of two surfaces. A
//    penumbra survives being averaged; a contact shadow is exactly the high-frequency signal that
//    does not.
//  * an explicit `valid` flag. The mask is built from the depth prepass, which draws opaque and
//    alpha-masked geometry only, so a *blended* surface has no mask texel of its own -- the depth
//    under it belongs to whatever is behind. The same is true at a disocclusion the prepass never
//    saw. Rather than let those pixels take a neighbouring surface's shadow, they say so and the
//    caller computes the term at full resolution.
fn shadowMaskLookup(screenUv: vec2<f32>, viewDepth: f32, slot: u32) -> MaskSample {
    var out: MaskSample;
    out.visibility = 1.0;
    out.valid = false;
    let size = frame.shadowMaskParams.zw;
    if (frame.shadowMaskParams.x < 0.5 || size.x < 1.0) {
        return out;
    }
    // Plain bilinear placement, and it was checked rather than assumed. A mask texel's centre falls
    // exactly between two full-resolution texels and the pass has to pick one of them, so its
    // sample arguably sits a quarter of a mask texel off where a bilinear filter puts it. Shifting
    // the lookup a quarter texel to compensate measured *worse* in both directions -- 14.7% and
    // 15.2% of the frame differing from the unmasked reference against 8.4% unshifted -- so the
    // reasoning is wrong somewhere and the number is what stands.
    let coord = screenUv * size - vec2<f32>(0.5);
    let base = floor(coord);
    let f = coord - base;
    var total = 0.0;
    var sum = 0.0;
    var bestAgreement = 0.0;
    var bestValue = 1.0;
    for (var i = 0u; i < 4u; i = i + 1u) {
        let offset = vec2<f32>(f32(i & 1u), f32((i >> 1u) & 1u));
        let texel = clamp(base + offset, vec2<f32>(0.0), size - vec2<f32>(1.0));
        let s = textureLoad(shadowMaskTexture, vec2<i32>(texel), 0);
        let bilinear = abs((1.0 - offset.x) - f.x) * abs((1.0 - offset.y) - f.y);
        // Depth agreement: relative, so the filter behaves the same near and far.
        let dz = abs(s.a - viewDepth) / max(viewDepth, 0.05);
        let agreement = exp(-dz * 24.0);
        let value = maskChannel(s, slot);
        sum = sum + value * bilinear * agreement;
        total = total + bilinear * agreement;
        if (agreement > bestAgreement) {
            bestAgreement = agreement;
            bestValue = value;
        }
    }
    // exp(-dz * 24) = 0.2 is a relative depth difference of 6.7%: past that, no tap in the
    // footprint is on this fragment's surface and the mask has nothing to say about it.
    if (bestAgreement <= 0.2) {
        return out;
    }
    out.valid = true;
    out.visibility = clamp(select(bestValue, sum / max(total, 1e-6), total > 0.02), 0.0, 1.0);
    return out;
}
