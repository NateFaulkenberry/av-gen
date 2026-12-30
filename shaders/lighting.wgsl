// Clustered forward lighting and area lights (ADR-033). Included by pbr_shade.wgsl, so meshes,
// procedural instances and raymarched SDF surfaces all take exactly this path.
//
// The shadow half of what used to live here -- shadow maps, PCSS, the screen-space contact march
// and the ambient-occlusion fetch -- is in shadows.wgsl, which this file includes. It was split
// out so shaders/shadow_mask.wgsl can compute the same terms in its own pass (ADR-087).
//
// Group 0 (the frame group) carries everything a shading pass needs beyond its own material:
// bindings 1-7 and 11 are declared by shadows.wgsl; this file adds
//   8  ltc1 / 9 ltc2     texture   the linearly-transformed-cone table (rebuilt at startup)
//   10 ltcSampler        sampler   filtering
// ADR-3376: the lit pass keeps the lookup as it was; the mask passes have the smaller push and the second look.
const kCloseCasters: bool = false;
#include "shadows.wgsl"

@group(0) @binding(8) var ltc1: texture_2d<f32>;
@group(0) @binding(9) var ltc2: texture_2d<f32>;
@group(0) @binding(10) var ltcSampler: sampler;


// Normalises, or returns the fallback when the vector is too short to have a direction. This used
// to call material.wgsl's matSafeNormalize, which meant this file could only be included by a
// module that had already included the material interpreter -- an undeclared dependency that
// water.wgsl (ADR-099), which wants the lighting and has no material program in it, tripped over
// immediately. One copy of four lines is cheaper than that coupling.
// ADR-1815: lit-shader specialisation. Each gate is `true` in the general shader, so every pipeline that does not set
// them is byte for byte the shader before ADR-1815; a specialised lit variant sets to `false` the features its scene
// never uses, and the compiler then drops their code (and the registers it held) from the light loop.
override LIT_TOON: bool = true;        // ADR-1071 cel lighting (a material's `toon`)
override LIT_STYLED: bool = true;      // ADR-058 the scene-wide stylised path (`environment.stylized`)
override LIT_AREA_LIGHTS: bool = true; // ADR-033 area, disk and tube lights (LTC and representative point)
override LIT_HEIGHT: bool = true;      // ADR-3147 a height map's parallax and its self-shadowing (pbr_shade.wgsl)

fn lightSafeNormalize(v: vec3<f32>, fallback: vec3<f32>) -> vec3<f32> {
    let len2 = dot(v, v);
    if (len2 > 1e-12) {
        return v * inverseSqrt(len2);
    }
    return fallback;
}

// ---- linearly transformed cones (area lights) ---------------------------------------------------

// The clamped-cosine integral of one polygon edge (Heitz et al. 2016).
fn integrateEdge(v1: vec3<f32>, v2: vec3<f32>) -> f32 {
    let cosTheta = clamp(dot(v1, v2), -0.9999, 0.9999);
    let theta = acos(cosTheta);
    return cross(v1, v2).z * (theta / max(sin(theta), 1e-4));
}

// Integrates a quadrilateral emitter through the linear transform `minv`. With the identity it is
// the exact Lambertian irradiance of the polygon; with the fitted matrix it is the GGX lobe.
fn ltcEvaluate(n: vec3<f32>, v: vec3<f32>, p: vec3<f32>, minv: mat3x3<f32>, q0: vec3<f32>, q1: vec3<f32>,
               q2: vec3<f32>, q3: vec3<f32>, twoSided: bool) -> f32 {
    // Shading frame with the view projected into the tangent plane, matching the table's fit.
    let t1 = normalize(v - n * dot(v, n));
    let t2 = cross(n, t1);
    let world = transpose(mat3x3<f32>(t1, t2, n));
    let m = minv * world;

    var l0 = m * (q0 - p);
    var l1 = m * (q1 - p);
    var l2 = m * (q2 - p);
    var l3 = m * (q3 - p);
    // Everything below the horizon contributes nothing; a cheap clamp instead of a full clip keeps
    // the branchless form and is what the reference implementation ships.
    if (l0.z < 0.0 && l1.z < 0.0 && l2.z < 0.0 && l3.z < 0.0) {
        return 0.0;
    }
    l0 = normalize(l0);
    l1 = normalize(l1);
    l2 = normalize(l2);
    l3 = normalize(l3);
    var sum = integrateEdge(l0, l1) + integrateEdge(l1, l2) + integrateEdge(l2, l3) + integrateEdge(l3, l0);
    sum = sum / (2.0 * PI);
    if (twoSided) {
        return abs(sum);
    }
    return max(sum, 0.0);
}

struct AreaCorners {
    p0: vec3<f32>,
    p1: vec3<f32>,
    p2: vec3<f32>,
    p3: vec3<f32>,
};

// A rect emitter's four corners, or the quad inscribing a disk (the ellipse solution reduces to
// this at the sizes worlds actually use, and it keeps one code path).
fn areaCorners(light: GpuLight) -> AreaCorners {
    let isDisk = light.positionType.w > LIGHT_RECT + 0.5;
    // A disk of radius r integrates like a square of side r * sqrt(pi), matching its area.
    let halfW = select(light.sizeSoft.x * 0.5, light.sizeSoft.z * 0.8862269, isDisk);
    let halfH = select(light.sizeSoft.y * 0.5, light.sizeSoft.z * 0.8862269, isDisk);
    let hx = light.tangent.xyz * halfW;
    let hy = light.up.xyz * halfH;
    let c = light.positionType.xyz;
    var out: AreaCorners;
    out.p0 = c - hx - hy;
    out.p1 = c + hx - hy;
    out.p2 = c + hx + hy;
    out.p3 = c - hx + hy;
    return out;
}

// ---- light evaluation ----------------------------------------------------------------------------

struct LightSample {
    diffuse: vec3<f32>,  // already multiplied by the light's radiance
    specular: vec3<f32>,
};

struct ShadeContext {
    worldPos: vec3<f32>,
    normal: vec3<f32>,
    view: vec3<f32>,       // towards the eye
    diffuseColor: vec3<f32>,
    f0: vec3<f32>,
    roughness: f32,
    alpha: f32,            // roughness squared
    nDotV: f32,
    screenUv: vec2<f32>,
    viewDepth: f32,
    rotation: f32,         // per-pixel PCF rotation
    jitter: f32,           // per-pixel contact-shadow offset
    // ADR-111: the *geometric* normal -- the interpolated vertex normal, front-facing corrected,
    // before the material program's perturbation and before the material's normal map. `normal`
    // above is the shading normal and is what every BRDF term here uses; this one is what the
    // shadow terms use, and the two are deliberately different vectors.
    //
    // A shadow map holds the depth of *rasterised geometry*, and the screen-space contact march
    // reads the depth buffer, which holds the same thing. Neither has ever heard of a normal map.
    // The normal offset and the slope-scaled bias exist to move a sample point off the surface the
    // shadow map recorded, so they have to be computed from the normal of that surface: offsetting
    // along a normal-mapped normal slides the lookup sideways across the surface by an amount that
    // tracks the texture rather than the geometry, which is acne in the troughs and detachment on
    // the peaks. Holbert's normal-offset shadows (2011) uses the vertex normal for exactly this
    // reason.
    //
    // It is also the only normal the half-resolution shadow mask can have. That pass runs before
    // the scene pass, over the linear depth of the prepass, so it reconstructs a geometric normal
    // from the depth buffer and has no way to learn about a material's normal map. Handing the
    // full-resolution path a shading normal here made the two paths compute different shadows for
    // the same fragment, so the frame changed when the mask was switched on -- which is the defect
    // ADR-111 is about.
    geoNormal: vec3<f32>,
    // ADR-087: whether this fragment may read the half-resolution shadow mask. False for a
    // blended surface, which the depth prepass never drew, so the mask under it describes
    // whatever is behind rather than the surface itself.
    maskable: bool,
    // ADR-133: this draw's material tier (0 full, 1 reduced lights, 2 flat) and the local-light
    // budget that goes with it. Both are uniform across the draw -- every branch below that reads
    // them is therefore wave-uniform, which is the condition ADR-118 found a saving needs in order
    // to be a saving. `localLightBudget` is 0xffffffff on the Full tier.
    tier: u32,
    localLightBudget: u32,
    // ADR-1071: the material's cel lighting, ObjectUniforms::toon0 and toon2.w. A ShadeContext is
    // zero-initialised, so every construction site that does not fill this -- water, the styled and
    // PBR paths -- has toon.x == 0 and takes the paths it always took.
    toon: vec4<f32>,       // x = lit bands (0 = off), y = edge softness, z = terminator, w = highlight strength
    toonHighlight: f32,    // highlight size (0 = a point, 1 = the whole lit side)
    // ADR-1143: anisotropic GGX. `anisotropy` 0 (a zero-initialised context, and every material that
    // does not ask) takes the isotropic lobe exactly as before; otherwise the lobe is stretched along
    // `anisoT` (> 0) or `anisoB` (< 0), both unit vectors in the tangent plane of `normal`.
    anisotropy: f32,
    anisoT: vec3<f32>,
    anisoB: vec3<f32>,
    // ADR-3147: how much of the first two directional lights a height map's own relief blocks at this fragment, 0..1
    // (pbr_shade.wgsl's parallax shadow march). Zero in a zero-initialised context, and on every surface without a
    // height map, so the lights are what they always were.
    heightShadow: vec2<f32>,
};

// ---- ADR-1143: anisotropic GGX and the thin-film tint ----------------------------------------------
//
// Anisotropic GGX after Burley (2012) with Kulla and Conty's (2017) parameterisation:
// alpha_t = alpha (1 + s), alpha_b = alpha (1 - s), floored so s = +-1 stays finite. The visibility
// term is the height-correlated anisotropic Smith (Heitz 2014). `alpha` is the lobe's isotropic alpha,
// already widened by a sphere or tube light's angular size, so the representative-point lights keep
// their normalisation. Returns D * V.
fn anisotropicGgxDV(ctx: ShadeContext, l: vec3<f32>, h: vec3<f32>, nDotH: f32, nDotL: f32, alpha: f32) -> f32 {
    let s = clamp(ctx.anisotropy, -1.0, 1.0);
    let at = max(alpha * (1.0 + s), 2e-3);
    let ab = max(alpha * (1.0 - s), 2e-3);
    let tH = dot(ctx.anisoT, h);
    let bH = dot(ctx.anisoB, h);
    let a2 = at * ab;
    let d = vec3<f32>(ab * tH, at * bH, a2 * nDotH);
    let w2 = a2 / max(dot(d, d), 1e-12);
    let distribution = a2 * w2 * w2 / PI;
    let tV = dot(ctx.anisoT, ctx.view);
    let bV = dot(ctx.anisoB, ctx.view);
    let tL = dot(ctx.anisoT, l);
    let bL = dot(ctx.anisoB, l);
    let lambdaV = nDotL * length(vec3<f32>(at * tV, ab * bV, ctx.nDotV));
    let lambdaL = ctx.nDotV * length(vec3<f32>(at * tL, ab * bL, nDotL));
    let visibility = 0.5 / max(lambdaV + lambdaL, 1e-5);
    return distribution * visibility;
}

// The specular lobe's D * V: the isotropic expression the lit path has always used, or the
// anisotropic one when the material asks (a uniform branch: the strength is the draw's).
fn specularLobeDV(ctx: ShadeContext, l: vec3<f32>, h: vec3<f32>, nDotH: f32, nDotL: f32, alpha: f32) -> f32 {
    if (ctx.anisotropy != 0.0) {
        return anisotropicGgxDV(ctx, l, h, nDotH, nDotL, alpha);
    }
    return distributionGgxL(nDotH, alpha) * visibilitySmithL(ctx.nDotV, nDotL, alpha);
}

// Wyman, Sloan and Shirley (2013): the multi-lobe fit of the CIE 1931 2-degree matching functions.
// scene/material_optics.cpp's `cieXyz` is this, line for line.
fn thinFilmLobe(x: f32, mu: f32, lo: f32, hi: f32) -> f32 {
    let t = (x - mu) * select(hi, lo, x < mu);
    return exp(-0.5 * t * t);
}

fn thinFilmCmf(lambda: f32) -> vec3<f32> {
    let x = 0.362 * thinFilmLobe(lambda, 442.0, 0.0624, 0.0374) + 1.056 * thinFilmLobe(lambda, 599.8, 0.0264, 0.0323)
          - 0.065 * thinFilmLobe(lambda, 501.1, 0.0490, 0.0382);
    let y = 0.821 * thinFilmLobe(lambda, 568.8, 0.0213, 0.0247) + 0.286 * thinFilmLobe(lambda, 530.9, 0.0613, 0.0322);
    let z = 1.217 * thinFilmLobe(lambda, 437.0, 0.0845, 0.0278) + 0.681 * thinFilmLobe(lambda, 459.0, 0.0385, 0.0725);
    return vec3<f32>(x, y, z);
}

fn thinFilmXyzToRgb(c: vec3<f32>) -> vec3<f32> {
    return vec3<f32>(3.2406 * c.x - 1.5372 * c.y - 0.4986 * c.z,
                     -0.9689 * c.x + 1.8758 * c.y + 0.0415 * c.z,
                     0.0557 * c.x - 0.2040 * c.y + 1.0570 * c.z);
}

// Thin-film interference as a tint on f0 (the Astral Forge prototype's `thinFilm`, generalised to any
// film ior and substrate). Airy reflectance of air | film | substrate at 16 wavelengths, 380..680 nm,
// folded to XYZ with the CIE fit and divided by the bare substrate's reflectance, so a film of zero
// thickness is exactly neutral. The substrate is one real amplitude: -sqrt(f0) for a conductor (a
// metal's phase flip), the Fresnel amplitude from the film into a dielectric of f0's ior otherwise.
// Evaluated once per fragment at N.V -- the angle of the mirror direction, so exact for the IBL lobe
// and for a sharp highlight; Belcour and Barla (2017) evaluate it per light at V.H and prefilter the
// spectrum analytically, which this does not. scene::thinFilmTint is the CPU twin.
fn thinFilmTint(cosView: f32, thicknessNm: f32, filmIor: f32, substrateF0: f32, metallic: f32) -> vec3<f32> {
    if (!(thicknessNm > 0.0)) {
        return vec3<f32>(1.0);
    }
    let n = max(filmIor, 1.0);
    let cosI = clamp(cosView, 0.0, 1.0);
    let sinT2 = (1.0 - cosI * cosI) / (n * n);
    let cosT = sqrt(max(1.0 - sinT2, 0.0));
    let r1 = (1.0 - n) / (1.0 + n);
    let a = sqrt(clamp(substrateF0, 1e-4, 0.98));
    let nb = (1.0 + a) / (1.0 - a);
    let r2 = metallic * (-a) + (1.0 - metallic) * ((n - nb) / (n + nb));
    let r0 = (r1 + r2) * (r1 + r2) / ((1.0 + r1 * r2) * (1.0 + r1 * r2));
    var acc = vec3<f32>(0.0);
    var norm = vec3<f32>(0.0);
    for (var k = 0; k < 16; k = k + 1) {
        let lambda = 380.0 + 20.0 * f32(k);
        let delta = 4.0 * PI * n * thicknessNm * cosT / lambda;
        let c = cos(delta);
        let r = (r1 * r1 + r2 * r2 + 2.0 * r1 * r2 * c) / (1.0 + r1 * r1 * r2 * r2 + 2.0 * r1 * r2 * c);
        let w = thinFilmCmf(lambda);
        acc = acc + w * (r / max(r0, 1e-6));
        norm = norm + w;
    }
    let white = thinFilmXyzToRgb(vec3<f32>(1.0));
    return max(thinFilmXyzToRgb(acc / norm) / max(white, vec3<f32>(1e-3)), vec3<f32>(0.0));
}

// ---- ADR-1071: cel lighting ----------------------------------------------------------------------
//
// One light's N.L, pushed to the shadow side by its shadow (visibility 0 is N.L = -1), measured from
// the terminator and cut into `bands` lit tones, each edge `softness` wide. x = the lit share (0 the
// shadow tone, 1 the brightest band), y = 1 on the lit side of the terminator (the highlight's mask).
fn toonBand(nDotL: f32, visibility: f32, ctx: ShadeContext) -> vec2<f32> {
    let bands = max(ctx.toon.x, 1.0);
    let s = max(ctx.toon.y, 1e-3);
    let terminator = ctx.toon.z;
    // The shadow is cut too, at half visibility: a soft or noisy visibility (a PCF penumbra, the
    // contact march's jitter, an SDF's soft shadow) would otherwise move N.L across a band edge and
    // print its noise as speckle in a flat tone.
    let w = 0.15 + s;
    let shade = smoothstep(0.5 - w, 0.5 + w, clamp(visibility, 0.0, 1.0));
    let x = mix(-1.0, nDotL, shade);
    let t = (x - terminator) / max(1.0 - terminator, 1e-3);
    let lit = smoothstep(-s, s, t);
    var q = 0.0;
    let count = u32(bands + 0.5);
    for (var k = 0u; k < count; k = k + 1u) {
        let e = f32(k) / bands;
        q = q + smoothstep(e - s, e + s, t);
    }
    return vec2<f32>(q / bands, lit);
}

// One light's contribution BEFORE the band: the flat lit tone (albedo / pi times the light's
// radiance, which is what the PBR path gives a surface facing the light) and the hard highlight.
// `evaluateLightToon` multiplies both by the band once it knows the shadow.
fn shadeToonUnbanded(ctx: ShadeContext, l: vec3<f32>, radiance: vec3<f32>) -> LightSample {
    var out: LightSample;
    out.diffuse = ctx.diffuseColor * radiance / PI;
    out.specular = vec3<f32>(0.0);
    if (ctx.toon.w > 0.0) {
        let h = lightSafeNormalize(l + ctx.view, ctx.normal);
        let size = clamp(ctx.toonHighlight, 0.0, 1.0);
        let edge = 1.0 - size * size;
        let s = max(ctx.toon.y, 1e-3) * 0.25;
        let hard = smoothstep(edge - s, edge + s, max(dot(ctx.normal, h), 0.0));
        out.specular = radiance * (ctx.toon.w * hard / PI);
    }
    return out;
}

fn distributionGgxL(nDotH: f32, alpha: f32) -> f32 {
    let a2 = alpha * alpha;
    let d = nDotH * nDotH * (a2 - 1.0) + 1.0;
    return a2 / (PI * d * d + 1e-7);
}

fn visibilitySmithL(nDotV: f32, nDotL: f32, alpha: f32) -> f32 {
    let a2 = alpha * alpha;
    let ggxV = nDotL * sqrt(nDotV * nDotV * (1.0 - a2) + a2);
    let ggxL = nDotV * sqrt(nDotL * nDotL * (1.0 - a2) + a2);
    return 0.5 / max(ggxV + ggxL, 1e-5);
}

fn fresnelSchlickL(cosTheta: f32, f0: vec3<f32>) -> vec3<f32> {
    return f0 + (vec3<f32>(1.0) - f0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

// Punctual (and representative-point) shading of one light.
fn painterlyRamp(illumination: f32) -> f32 {
    return 0.18 + 0.42 * smoothstep(0.08, 0.38, illumination)
                + 0.40 * smoothstep(0.58, 0.88, illumination);
}

fn shadePainterly(ctx: ShadeContext, direction: vec3<f32>, radiance: vec3<f32>) -> LightSample {
    var result: LightSample;
    let incidence = dot(ctx.normal, direction);
    let diffuse = painterlyRamp(incidence * 0.7 + 0.15);
    let halfway = lightSafeNormalize(direction + ctx.view, ctx.normal);
    let highlight = smoothstep(mix(0.92, 0.72, ctx.roughness), 0.99,
                               max(dot(ctx.normal, halfway), 0.0));
    result.diffuse = ctx.diffuseColor * radiance * (diffuse / PI);
    result.specular = radiance * (highlight * (1.0 - ctx.roughness) * 0.12)
                     * smoothstep(0.0, 0.25, incidence);
    return result;
}

fn shadePunctual(light: GpuLight, ctx: ShadeContext, l: vec3<f32>, attenuation: f32,
                 alphaOverride: f32) -> LightSample {
    if (LIT_STYLED && frame.lightCounts.z > 0.5) {
        return shadePainterly(ctx, l, light.colorIntensity.rgb * attenuation);
    }
    var out: LightSample;
    out.diffuse = vec3<f32>(0.0);
    out.specular = vec3<f32>(0.0);
    let nDotL = dot(ctx.normal, l);
    if (nDotL <= 0.0 || attenuation <= 0.0) {
        return out;
    }
    let h = normalize(l + ctx.view);
    let nDotH = max(dot(ctx.normal, h), 0.0);
    let vDotH = max(dot(ctx.view, h), 0.0);
    let f = fresnelSchlickL(vDotH, ctx.f0);
    let spec = specularLobeDV(ctx, l, h, nDotH, nDotL, alphaOverride) * f;
    let diff = (vec3<f32>(1.0) - f) * ctx.diffuseColor / PI;
    let radiance = light.colorIntensity.rgb * attenuation * nDotL;
    out.diffuse = diff * radiance;
    out.specular = spec * radiance;
    return out;
}

// Rect and Disk through linearly transformed cones.
fn shadeArea(light: GpuLight, ctx: ShadeContext) -> LightSample {
    var out: LightSample;
    out.diffuse = vec3<f32>(0.0);
    out.specular = vec3<f32>(0.0);
    let corners = areaCorners(light);
    let identity = mat3x3<f32>(vec3<f32>(1.0, 0.0, 0.0), vec3<f32>(0.0, 1.0, 0.0), vec3<f32>(0.0, 0.0, 1.0));
    let diffuse = ltcEvaluate(ctx.normal, ctx.view, ctx.worldPos, identity, corners.p0, corners.p1, corners.p2,
                              corners.p3, false);
    if (diffuse <= 0.0) {
        return out;
    }
    // The table is indexed by (roughness, n.v) with a half-texel inset so the edges do not clamp.
    let uv = vec2<f32>(ctx.nDotV, ctx.roughness) * (31.0 / 32.0) + vec2<f32>(0.5 / 32.0);
    let t1 = textureSampleLevel(ltc1, ltcSampler, uv, 0.0);
    let t2 = textureSampleLevel(ltc2, ltcSampler, uv, 0.0);
    let minv = mat3x3<f32>(vec3<f32>(t1.x, 0.0, t1.w), vec3<f32>(0.0, t1.z, 0.0), vec3<f32>(t1.y, 0.0, 1.0));
    let specular = ltcEvaluate(ctx.normal, ctx.view, ctx.worldPos, minv, corners.p0, corners.p1, corners.p2,
                               corners.p3, false);
    // Range window so a rect light still respects its authored reach.
    var window = 1.0;
    if (light.directionRange.w > 0.0) {
        let d = distance(light.positionType.xyz, ctx.worldPos) / light.directionRange.w;
        let w = clamp(1.0 - d * d * d * d, 0.0, 1.0);
        window = w * w;
    }
    let radiance = light.colorIntensity.rgb * window;
    out.diffuse = ctx.diffuseColor * radiance * diffuse;
    out.specular = radiance * specular * (ctx.f0 * t2.x + vec3<f32>(t2.y));
    return out;
}

// Tube and Sphere through the representative point (Karis 2013).
fn shadeRepresentative(light: GpuLight, ctx: ShadeContext) -> LightSample {
    let r = max(light.sizeSoft.z, 1e-3);
    let reflected = reflect(-ctx.view, ctx.normal);
    var center = light.positionType.xyz;
    if (light.positionType.w > LIGHT_TUBE - 0.5 && light.positionType.w < LIGHT_TUBE + 0.5) {
        // Closest point on the tube's axis to the reflection ray.
        let halfLength = max(light.sizeSoft.x * 0.5, 1e-4);
        let axis = light.tangent.xyz;
        let a = center - axis * halfLength;
        let b = center + axis * halfLength;
        let ab = b - a;
        let t = clamp(dot(ctx.worldPos - a, ab) / max(dot(ab, ab), 1e-6), 0.0, 1.0);
        center = a + ab * t;
    }
    let toCenter = center - ctx.worldPos;

    // Sphere: the closest point on the emitter to the reflection ray.
    let toRay = dot(toCenter, reflected) * reflected - toCenter;
    let representative = toCenter + toRay * clamp(r / max(length(toRay), 1e-4), 0.0, 1.0);
    let l = normalize(representative);
    let dist2 = max(dot(toCenter, toCenter), 1e-4);
    var attenuation = 1.0 / dist2;
    if (light.directionRange.w > 0.0) {
        let d = sqrt(dist2) / light.directionRange.w;
        let w = clamp(1.0 - d * d * d * d, 0.0, 1.0);
        attenuation = attenuation * w * w;
    }
    // The emitter's area turns its radiance into an intensity (the CPU packs nits for area kinds).
    var area = PI * r * r;
    if (light.positionType.w > LIGHT_TUBE - 0.5 && light.positionType.w < LIGHT_TUBE + 0.5) {
        area = 2.0 * r * max(light.sizeSoft.x, 1e-3);
    }
    // Sphere-light normalisation: widen the lobe by the emitter's angular size.
    let widened = clamp(ctx.alpha + r / (3.0 * sqrt(dist2)), 0.0, 1.0);
    let energy = ctx.alpha / max(widened, 1e-4);
    var sample = shadePunctual(light, ctx, l, attenuation * area, widened);
    sample.specular = sample.specular * energy * energy;
    // Diffuse comes from the emitter centre, which is stable at grazing angles.
    let diffuseSample = shadePunctual(light, ctx, normalize(toCenter), attenuation * area, ctx.alpha);
    sample.diffuse = diffuseSample.diffuse;
    return sample;
}

// One light, whatever kind, including its shadow and contact shadow.
fn evaluateLight(index: u32, ctx: ShadeContext) -> LightSample {
    let light = sceneLights[index];
    var sample: LightSample;
    sample.diffuse = vec3<f32>(0.0);
    sample.specular = vec3<f32>(0.0);
    var toLight = vec3<f32>(0.0, 1.0, 0.0);

    let kind = light.positionType.w;
    if (kind < LIGHT_POINT - 0.5) {
        toLight = -light.directionRange.xyz;
        sample = shadePunctual(light, ctx, toLight, 1.0, ctx.alpha);
    } else if (kind < LIGHT_SPOT + 0.5) {
        let delta = light.positionType.xyz - ctx.worldPos;
        let dist2 = max(dot(delta, delta), 1e-4);
        let dist = sqrt(dist2);
        toLight = delta / dist;
        var attenuation = 1.0 / dist2;
        if (light.directionRange.w > 0.0) {
            let d = dist / light.directionRange.w;
            let w = clamp(1.0 - d * d * d * d, 0.0, 1.0);
            attenuation = attenuation * w * w;
        }
        if (kind > LIGHT_POINT + 0.5) {
            let cosAngle = dot(-toLight, light.directionRange.xyz);
            let spot = clamp((cosAngle - light.cone.x) * light.cone.y, 0.0, 1.0);
            attenuation = attenuation * spot * spot;
        }
        sample = shadePunctual(light, ctx, toLight, attenuation, ctx.alpha);
    } else if (!LIT_AREA_LIGHTS) {
        return sample; // ADR-1815: a variant whose scene has no area light never reaches here
    } else if (kind < LIGHT_DISK + 0.5) {
        toLight = normalize(light.positionType.xyz - ctx.worldPos);
        sample = shadeArea(light, ctx);
    } else {
        toLight = normalize(light.positionType.xyz - ctx.worldPos);
        sample = shadeRepresentative(light, ctx);
    }

    if (light.extra.x > 0.5 || ctx.tier >= 2u) {
        // §24: the flat tier's shadow and specular budget is zero. Both branches are uniform.
        sample.specular = vec3<f32>(0.0);
    }
    if (light.extra.y > 0.5) {
        sample.diffuse = vec3<f32>(0.0);
    }
    let lit = max(max(sample.diffuse.r + sample.diffuse.g + sample.diffuse.b,
                      sample.specular.r + sample.specular.g + sample.specular.b), 0.0);
    if (lit <= 0.0) {
        return sample;
    }
    // §24, ADR-133: the shadow budget is part of the material tier. The flat tier receives no
    // shadow term at all -- no mask read, no cascade lookup, no blocker search, no contact march.
    // The test is on a uniform, so the whole wave takes it together.
    if (ctx.tier >= 2u) {
        return sample;
    }

    // ADR-087: the leading directional lights have had their *shadow map* term computed for them at
    // half resolution, in shaders/shadow_mask.wgsl, before this pass started. Reading it back costs
    // four texel loads; computing it costs a PCSS blocker search and a filtered cascade lookup. The
    // mask is consulted only where it has something to say about *this* surface -- everywhere else
    // the full computation runs unchanged, which is what keeps blended geometry (never drawn into
    // the depth prepass), disocclusions and every local light correct.
    // The normal every shadow term below is biased along. Guarded rather than used raw: a
    // ShadeContext is zero-initialised, so a future construction site that forgets to fill
    // `geoNormal` would otherwise silently bias along the zero vector -- an offset of nothing and a
    // slope scale pinned at its maximum, which reads as a scene-wide shadow bias bug with no
    // obvious cause. Falling back to the shading normal restores the old behaviour instead.
    let visibility = lightVisibility(index, light, ctx, toLight);
    sample.diffuse = sample.diffuse * visibility;
    sample.specular = sample.specular * visibility;
    return sample;
}

// The shadow of light `index` at this fragment: the map term (from the half-resolution mask where it
// is valid) combined by minimum with the contact march. Split out of `evaluateLight` unchanged by
// ADR-1071, which needs the same number for the cel band.
fn lightVisibility(index: u32, light: GpuLight, ctx: ShadeContext, toLight: vec3<f32>) -> f32 {
    let kind = light.positionType.w;
    let shadowNormal = select(ctx.normal, ctx.geoNormal, dot(ctx.geoNormal, ctx.geoNormal) > 0.5);

    var visibility = -1.0;
    if (ctx.maskable && index < u32(frame.shadowMaskParams.y + 0.5)) {
        let masked = shadowMaskLookup(ctx.screenUv, ctx.viewDepth, index);
        if (masked.valid) {
            visibility = masked.visibility;
        }
    }
    // ADR-3376: at `shadowMaskParams.x` 2 the mask goes over the term computed here instead of replacing it.
    if (visibility < 0.0 || frame.shadowMaskParams.x > 1.5) {
        let own = shadowFactor(light, ctx.worldPos, shadowNormal, toLight, ctx.viewDepth, ctx.rotation,
                               shadowTaps());
        visibility = select(own, min(own, visibility), visibility >= 0.0);
    }
    // The contact march is per-light and independent of the map: a point or area light never gets
    // a map at all, and this is the only shadow it has (ADR-034). Combined by minimum, so whichever
    // says "occluded" wins. It stays at full resolution whether or not the map term was masked --
    // it is the one term that does not survive being computed once per 2x2 (see shadow_mask.wgsl).
    // The reduced tier keeps the contact march for the directional lights -- it is what grounds a
    // plant on the terrain -- and drops it for local ones, which is where the per-fragment count
    // multiplies. `kind` is per light and the tier is per draw, so this is uniform per iteration.
    let contactAllowed = ctx.tier < 1u || kind < LIGHT_POINT - 0.5;
    if (light.tangent.w > 0.5 && light.up.w > 0.0 && contactAllowed) {
        let contact = contactShadow(ctx.worldPos, shadowNormal, toLight, ctx.screenUv, ctx.viewDepth, ctx.jitter);
        var strength = clamp(light.up.w, 0.0, 1.0);
        if (kForRender) { // ADR-3377
            strength = strength * contactFacing(triangleNormal, shadowNormal, toLight);
        }
        visibility = min(visibility, mix(1.0, contact, strength));
    }
    return visibility;
}

// ADR-1071: one light under cel lighting. Every kind is lit from one direction -- an area light from
// its centre, at the brightness a surface facing it would receive -- because a band is a cut of one
// N.L; the shadow is `lightVisibility`, exactly the PBR path's, folded into the band so a cast shadow
// lands as the shadow tone with the same hard edge as the terminator.
fn evaluateLightToon(index: u32, ctx: ShadeContext) -> LightSample {
    let light = sceneLights[index];
    var sample: LightSample;
    sample.diffuse = vec3<f32>(0.0);
    sample.specular = vec3<f32>(0.0);
    let kind = light.positionType.w;
    var toLight = -light.directionRange.xyz;
    var radiance = light.colorIntensity.rgb;
    if (kind > LIGHT_POINT - 0.5) {
        let delta = light.positionType.xyz - ctx.worldPos;
        let dist2 = max(dot(delta, delta), 1e-4);
        let dist = sqrt(dist2);
        toLight = delta / dist;
        var window = 1.0;
        if (light.directionRange.w > 0.0) {
            let d = dist / light.directionRange.w;
            let w = clamp(1.0 - d * d * d * d, 0.0, 1.0);
            window = w * w;
        }
        if (kind < LIGHT_SPOT + 0.5) {
            var attenuation = window / dist2;
            if (kind > LIGHT_POINT + 0.5) {
                let cosAngle = dot(-toLight, light.directionRange.xyz);
                let spot = clamp((cosAngle - light.cone.x) * light.cone.y, 0.0, 1.0);
                attenuation = attenuation * spot * spot;
            }
            radiance = radiance * attenuation;
        } else if (kind < LIGHT_DISK + 0.5) {
            // A rect or disk: radiance x the form factor of the emitter seen face on, times pi to
            // undo the 1/pi the unbanded tone divides by (the LTC path's diffuse has no 1/pi).
            let isDisk = kind > LIGHT_RECT + 0.5;
            let area = select(light.sizeSoft.x * light.sizeSoft.y, PI * light.sizeSoft.z * light.sizeSoft.z, isDisk);
            let facing = abs(dot(cross(light.tangent.xyz, light.up.xyz), toLight));
            radiance = radiance * (window * PI * area * facing / (PI * dist2 + area));
        } else {
            // A tube or sphere: its centre as a point, its area turning radiance into intensity, as
            // shadeRepresentative does.
            let r = max(light.sizeSoft.z, 1e-3);
            var area = PI * r * r;
            if (kind > LIGHT_TUBE - 0.5 && kind < LIGHT_TUBE + 0.5) {
                area = 2.0 * r * max(light.sizeSoft.x, 1e-3);
            }
            radiance = radiance * (window * area / dist2);
        }
    }
    sample = shadeToonUnbanded(ctx, toLight, radiance);
    if (light.extra.x > 0.5 || ctx.tier >= 2u) {
        sample.specular = vec3<f32>(0.0);
    }
    if (light.extra.y > 0.5) {
        sample.diffuse = vec3<f32>(0.0);
    }
    let nDotL = dot(ctx.normal, toLight);
    var visibility = 1.0;
    let lit = max(max(sample.diffuse.r + sample.diffuse.g + sample.diffuse.b,
                      sample.specular.r + sample.specular.g + sample.specular.b), 0.0);
    // The same budget rules as evaluateLight: no shadow work where nothing is lit, none on the flat
    // tier, and none on the dark side of the terminator, where the band is already the shadow tone.
    if (lit > 0.0 && ctx.tier < 2u && nDotL > ctx.toon.z - max(ctx.toon.y, 1e-3) * 2.0) {
        visibility = lightVisibility(index, light, ctx, toLight);
    }
    let band = toonBand(nDotL, visibility, ctx);
    sample.diffuse = sample.diffuse * band.x;
    sample.specular = sample.specular * band.y;
    return sample;
}

// The uniform fallback path: the original punctual evaluation over `frame.lights`.
fn uniformLightRadiance(light: Light, worldPos: vec3<f32>) -> vec4<f32> {
    let kind = light.positionType.w;
    if (kind < 0.5) {
        return vec4<f32>(-light.directionRange.xyz, 1.0);
    }
    let toLight = light.positionType.xyz - worldPos;
    let dist2 = max(dot(toLight, toLight), 1e-4);
    let dist = sqrt(dist2);
    let l = toLight / dist;
    var attenuation = 1.0 / dist2;
    let range = light.directionRange.w;
    if (range > 0.0) {
        let ratio = dist / range;
        let window = clamp(1.0 - ratio * ratio * ratio * ratio, 0.0, 1.0);
        attenuation = attenuation * window * window;
    }
    if (kind > 1.5) {
        let cosAngle = dot(-l, light.directionRange.xyz);
        let spot = clamp((cosAngle - light.cone.x) * light.cone.y, 0.0, 1.0);
        attenuation = attenuation * spot * spot;
    }
    return vec4<f32>(l, attenuation);
}

fn shadeUniform(light: Light, ctx: ShadeContext, l: vec3<f32>, attenuation: f32) -> LightSample {
    if (LIT_STYLED && frame.lightCounts.z > 0.5) {
        return shadePainterly(ctx, l, light.colorIntensity.rgb * attenuation);
    }
    var out: LightSample;
    out.diffuse = vec3<f32>(0.0);
    out.specular = vec3<f32>(0.0);
    let nDotL = dot(ctx.normal, l);
    if (nDotL <= 0.0 || attenuation <= 0.0) {
        return out;
    }
    let h = normalize(l + ctx.view);
    let nDotH = max(dot(ctx.normal, h), 0.0);
    let vDotH = max(dot(ctx.view, h), 0.0);
    let f = fresnelSchlickL(vDotH, ctx.f0);
    let spec = specularLobeDV(ctx, l, h, nDotH, nDotL, ctx.alpha) * f;
    let diff = (vec3<f32>(1.0) - f) * ctx.diffuseColor / PI;
    let radiance = light.colorIntensity.rgb * attenuation * nDotL;
    out.diffuse = diff * radiance;
    out.specular = spec * radiance;
    return out;
}

// The froxel this fragment belongs to (ADR-033).
fn clusterIndexFor(screenUv: vec2<f32>, viewDepth: f32) -> u32 {
    let dims = vec3<u32>(u32(frame.clusterParams.x), u32(frame.clusterParams.y), u32(frame.clusterParams.z));
    let ix = min(u32(clamp(screenUv.x, 0.0, 0.9999) * f32(dims.x)), dims.x - 1u);
    // The grid's y runs bottom-up (NDC order), the screen's runs top-down.
    let iy = min(u32(clamp(1.0 - screenUv.y, 0.0, 0.9999) * f32(dims.y)), dims.y - 1u);
    let depth = max(viewDepth, frame.clusterDepth.z);
    let slice = i32(floor(log2(depth) * frame.clusterDepth.x + frame.clusterDepth.y));
    let iz = u32(clamp(slice, 0, i32(dims.z) - 1));
    return (iz * dims.y + iy) * dims.x + ix;
}

// ADR-1071: the toon branch is chosen per draw (the gate is the object's uniform), so the whole wave
// takes the same side.
fn evaluateLightAny(index: u32, ctx: ShadeContext) -> LightSample {
    if (LIT_TOON && ctx.toon.x > 0.5) {
        return evaluateLightToon(index, ctx);
    }
    return evaluateLight(index, ctx);
}

// Direct lighting: every directional light, then the local lights of this fragment's froxel (or
// all of them on the uniform fallback tier, where the packed buffer holds at most eight).
fn directLighting(ctx: ShadeContext) -> LightSample {
    var total: LightSample;
    total.diffuse = vec3<f32>(0.0);
    total.specular = vec3<f32>(0.0);
    let directional = u32(frame.lightCounts.x + 0.5);
    let totalLights = u32(frame.lightCounts.y + 0.5);
    if (frame.clusterParams.w > 0.5) {
        // Directional lights reach every fragment, so they never enter the grid.
        let down = waterDownwelling(ctx.worldPos); // ADR-1910: 1 unless the scene has a water column
        for (var i = 0u; i < directional; i = i + 1u) {
            var s = evaluateLightAny(i, ctx);
            // ADR-3147: the grooves a height map shadows from this light (none on a surface without one).
            if (LIT_HEIGHT && i < 2u && ctx.heightShadow[i] > 0.0) {
                let lit = 1.0 - ctx.heightShadow[i];
                s.diffuse = s.diffuse * lit;
                s.specular = s.specular * lit;
            }
            total.diffuse = total.diffuse + s.diffuse * down;
            total.specular = total.specular + s.specular * down;
        }
        let cluster = clusterIndexFor(ctx.screenUv, ctx.viewDepth);
        let clusterCount = u32(frame.clusterParams.x * frame.clusterParams.y * frame.clusterParams.z);
        // ADR-133: the tier's local-light budget. The froxel list's order is the light buffer's
        // order, which is stable for a given scene and frame, so the subset a capped fragment
        // evaluates is deterministic -- the same frame renders identically twice (§41).
        let count = min(min(clusterLights[cluster], MAX_LIGHTS_PER_CLUSTER), ctx.localLightBudget);
        let base = clusterCount + cluster * MAX_LIGHTS_PER_CLUSTER;
        for (var i = 0u; i < count; i = i + 1u) {
            let index = directional + clusterLights[base + i];
            if (index >= totalLights) {
                continue;
            }
            let s = evaluateLightAny(index, ctx);
            let path = waterPathFrom(sceneLights[index].positionType.xyz, ctx.worldPos); // ADR-1910
            total.diffuse = total.diffuse + s.diffuse * path;
            total.specular = total.specular + s.specular * path;
        }
    } else {
        // The pre-ADR-033 fallback tier: the eight lights of the uniform array, no clusters, no
        // shadows and no area kinds, so a frame rendered on this tier matches the old renderer.
        let uniformCount = u32(frame.envParams.z + 0.5);
        for (var i = 0u; i < MAX_LIGHTS; i = i + 1u) {
            if (i >= uniformCount) { break; }
            let light = frame.lights[i];
            let lr = uniformLightRadiance(light, ctx.worldPos);
            var s = shadeUniform(light, ctx, lr.xyz, lr.w);
            if (LIT_TOON && ctx.toon.x > 0.5) { // ADR-1071, unshadowed as this tier always is
                s = shadeToonUnbanded(ctx, lr.xyz, light.colorIntensity.rgb * lr.w);
                let band = toonBand(dot(ctx.normal, lr.xyz), 1.0, ctx);
                s.diffuse = s.diffuse * band.x;
                s.specular = s.specular * band.y;
            }
            total.diffuse = total.diffuse + s.diffuse;
            total.specular = total.specular + s.specular;
        }
    }
    return total;
}
