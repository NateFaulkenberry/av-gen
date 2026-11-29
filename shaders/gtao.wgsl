// Ground-truth ambient occlusion (ADR-034), after Jimenez et al. 2016. Two half-resolution passes:
//
//   fs_gtao     horizon search over the linear depth target in `slices` directions, giving the
//               ground-truth visibility integral and a bent normal;
//   fs_temporal reprojects the previous result with the camera motion, clamps it to the
//               neighbourhood of the new one and blends -- or, stateless (ADR-2218, the Offline
//               tier), reads no history and resolves the raw occlusion spatially instead.
//
// Output: rg = octahedral bent normal (world space), b = visibility, a = view depth (which the
// shading pass uses to weight its bilateral upsample).
//
// The per-pixel rotation and offset come from interleaved gradient noise indexed by the frame
// number, never by a clock, so two renders of the same frame are bit-identical.
#include "common.wgsl"

struct AoUniforms {
    sizes: vec4<f32>,      // AO width, height, 1 / width, 1 / height
    fullSize: vec4<f32>,   // scene width, height, 1 / width, 1 / height
    params: vec4<f32>,     // world radius, strength, slice count, steps per slice
    temporal: vec4<f32>,   // frame index, history blend, 1 when a history exists, thickness
    projection: vec4<f32>, // tan(fovY/2) * aspect, tan(fovY/2), near, far
    fade: vec4<f32>,       // distance fade: start, end (view depth, metres; end <= start = off); z = 1 stateless
};

@group(1) @binding(0) var<uniform> ao: AoUniforms;
@group(1) @binding(1) var linearDepth: texture_2d<f32>;
@group(1) @binding(2) var aoHistory: texture_2d<f32>;
@group(1) @binding(3) var aoRaw: texture_2d<f32>;
// ADR-1813: the depth prepass's surface normals (rg = octahedral world normal, b = axial depth written at, a = 1), or
// a 1x1 placeholder when there are none.
@group(1) @binding(4) var prepassNormal: texture_2d<f32>;

struct FsIn {
    @builtin(position) clip: vec4<f32>,
    @location(0) uv: vec2<f32>,
};

@vertex
fn vs_fullscreen(@builtin(vertex_index) index: u32) -> FsIn {
    var positions = array<vec2<f32>, 3>(vec2<f32>(-1.0, -1.0), vec2<f32>(3.0, -1.0), vec2<f32>(-1.0, 3.0));
    let p = positions[index];
    var out: FsIn;
    out.clip = vec4<f32>(p, 0.0, 1.0);
    out.uv = vec2<f32>(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
    return out;
}

// Interleaved gradient noise offset by the frame index: deterministic and temporally varying.
fn aoNoise(pixel: vec2<f32>, offset: f32) -> f32 {
    let p = pixel + vec2<f32>(offset * 5.588238, offset * 3.141593);
    return fract(52.9829189 * fract(dot(p, vec2<f32>(0.06711056, 0.00583715))));
}

fn depthAt(uv: vec2<f32>) -> f32 {
    let texel = clamp(uv * ao.fullSize.xy, vec2<f32>(0.0), ao.fullSize.xy - vec2<f32>(1.0));
    return textureLoad(linearDepth, vec2<i32>(texel), 0).r;
}

// View-space position of a screen point at view depth `d` (the camera looks down -Z).
fn viewPosition(uv: vec2<f32>, d: f32) -> vec3<f32> {
    let ndc = vec2<f32>(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return vec3<f32>(ndc.x * ao.projection.x * d, ndc.y * ao.projection.y * d, -d);
}

fn viewToWorldDirection(v: vec3<f32>) -> vec3<f32> {
    return frame.cameraRight.xyz * v.x + frame.cameraUp.xyz * v.y - frame.cameraForward.xyz * v.z;
}

fn viewToWorldPoint(v: vec3<f32>) -> vec3<f32> {
    return frame.cameraPos.xyz + viewToWorldDirection(v);
}

// Best-fit normal from the depth buffer: pick the closer neighbour on each axis so silhouettes do
// not smear a normal across them.
//
// The orientation comes from the winding of the two differences and never from a test against the
// view direction (ADR-087). `dx` runs along +x in view space and `dy` along -y, so `cross(dy, dx)`
// is the side facing the camera whatever the surface's angle; the `normal.z < 0` test this used to
// do is a coin flip on a surface seen nearly edge-on, which is most of the ground in a landscape.
// It shows up here as almost nothing -- 5.4% of Glowmere's pixels move and 99.5% of those by one or
// two of 255, because the horizon integral weights each slice by how much of the normal lies in it
// and a flipped grazing normal barely lies in any -- but the identical code in the shadow mask put
// bands of acne across the whole frame, so it is not left standing in either place.
fn depthNormal(uv: vec2<f32>, p: vec3<f32>) -> vec3<f32> {
    let step = ao.fullSize.zw;
    let left = viewPosition(uv - vec2<f32>(step.x, 0.0), depthAt(uv - vec2<f32>(step.x, 0.0)));
    let right = viewPosition(uv + vec2<f32>(step.x, 0.0), depthAt(uv + vec2<f32>(step.x, 0.0)));
    let down = viewPosition(uv - vec2<f32>(0.0, step.y), depthAt(uv - vec2<f32>(0.0, step.y)));
    let up = viewPosition(uv + vec2<f32>(0.0, step.y), depthAt(uv + vec2<f32>(0.0, step.y)));
    let dx = select(right - p, p - left, abs(left.z - p.z) < abs(right.z - p.z));
    let dy = select(up - p, p - down, abs(down.z - p.z) < abs(up.z - p.z));
    let n = cross(dy, dx);
    if (dot(n, n) < 1e-12) {
        return vec3<f32>(0.0, 0.0, 1.0);
    }
    return normalize(n);
}

// ADR-1813: the surface's own normal in view space, from the depth prepass, where it wrote one for the surface that is
// in the depth buffer now; `vec4(0)` where it did not (the caller then uses the depth-derived normal, as before).
//
// Why: the depth reconstruction is what drew dark fins along long, thin triangles (a landscape's RTIN walls). Across
// one pixel the depth differences mix two facets, the normal flips between them, and the horizon search reads the
// facet edge as an occluder. The interpolated vertex normal the lit pass shades with has no such edge.
fn prepassViewNormal(uv: vec2<f32>, p: vec3<f32>, depth: f32) -> vec4<f32> {
    let size = textureDimensions(prepassNormal, 0);
    if (size.x <= 1u) {
        return vec4<f32>(0.0);
    }
    let texel = clamp(vec2<i32>(uv * ao.fullSize.xy), vec2<i32>(0), vec2<i32>(size) - vec2<i32>(1));
    let s = textureLoad(prepassNormal, texel, 0);
    // a = 1 where an entity wrote it, and only if that entity is still the nearest surface here (a procedural or a
    // raymarched SDF drawn after it may cover it). The tolerance is f16's precision on the stored depth.
    if (s.a < 0.5 || abs(s.b - depth) > max(depth * 2.0e-3, 1.0e-3)) {
        return vec4<f32>(0.0);
    }
    let w = octDecode(s.rg);
    let viewN = vec3<f32>(dot(w, frame.cameraRight.xyz), dot(w, frame.cameraUp.xyz), -dot(w, frame.cameraForward.xyz));
    // A vertex normal can face slightly away at a silhouette; keep it on the camera's side of the surface.
    if (dot(viewN, -p) <= 0.0) {
        return vec4<f32>(0.0);
    }
    return vec4<f32>(normalize(viewN), 1.0);
}

@fragment
fn fs_gtao(in: FsIn) -> @location(0) vec4<f32> {
    let uv = in.uv;
    let depth = depthAt(uv);
    let far = ao.projection.w;
    if (depth <= 0.0 || depth >= far * 0.999) {
        return vec4<f32>(octEncode(vec3<f32>(0.0, 1.0, 0.0)), 1.0, depth);
    }
    let p = viewPosition(uv, depth);
    // ADR-1813: the prepass's vertex normal where there is one. The depth buffer still holds the facets, so a sample on
    // this pixel's own facet stands above the smooth normal's tangent plane by its distance times the sine of the angle
    // between the two; that much is the surface itself, not an occluder, and the threshold below rises by it. Where
    // the two normals agree (a flat or smoothly tessellated surface) nothing changes; with no prepass normal, `facetTilt`
    // is 0 and this is exactly the previous code.
    let facetN = depthNormal(uv, p);
    let prepassN = prepassViewNormal(uv, p, depth);
    let usePrepass = prepassN.w > 0.5;
    let n = select(facetN, prepassN.xyz, usePrepass);
    let facetTilt = select(0.0, clamp(length(cross(prepassN.xyz, facetN)), 0.0, 1.0), usePrepass);
    let v = normalize(-p);

    let radius = ao.params.x;
    // The world radius in pixels at this depth; clamped so near geometry does not stall the march.
    let radiusPixels = clamp(radius * ao.projection.y * 0.0 + radius / max(depth, 1e-3) *
                                 (0.5 * ao.fullSize.y / max(ao.projection.y, 1e-4)),
                             4.0, 96.0);
    // How high a sample must stand above this point's tangent plane before it counts as an
    // occluder. Without such a test a smooth surface occludes itself: every sample along a slice is
    // coplanar with the centre, and at a grazing angle the direction to it is nearly the view
    // direction, so the horizon search reads the surface's own recession as a wall. That is
    // invisible on objects seen from a normal angle and impossible to miss on terrain, where most
    // of the frame is ground running away from the camera -- it turns every smooth hillside into a
    // flat grey wash. With the test, a plane returns exactly full visibility from every angle,
    // which is the property the term is supposed to have. The threshold is a pixel footprint or
    // two, so it scales with distance instead of being a constant tuned for one scene's scale.
    let pixelWorld = depth * 2.0 * ao.projection.y / max(ao.fullSize.y, 1.0);
    let occluderBias = max(pixelWorld * 1.5, radius * 0.02);
    let slices = max(u32(ao.params.z), 1u);
    let steps = max(u32(ao.params.w), 1u);
    let pixel = in.clip.xy;
    let rotation = aoNoise(pixel, ao.temporal.x);
    let offset = aoNoise(pixel + vec2<f32>(37.0, 17.0), ao.temporal.x);

    var visibility = 0.0;
    var bent = vec3<f32>(0.0);
    for (var s = 0u; s < slices; s = s + 1u) {
        let phi = PI * (f32(s) + rotation) / f32(slices);
        let sliceDir = vec2<f32>(cos(phi), sin(phi));
        let planeNormal = normalize(cross(vec3<f32>(sliceDir, 0.0), v));
        let tangent = cross(v, planeNormal);
        let projected = n - planeNormal * dot(n, planeNormal);
        let projLength = length(projected);
        if (projLength < 1e-4) {
            continue;
        }
        let projNormal = projected / projLength;
        let cosN = clamp(dot(projNormal, v), -1.0, 1.0);
        let signN = select(1.0, -1.0, dot(projNormal, tangent) > 0.0);
        let nAngle = signN * acos(cosN);

        var horizons = vec2<f32>(-1.0, -1.0);
        for (var side = 0u; side < 2u; side = side + 1u) {
            let dir = select(sliceDir, -sliceDir, side == 1u);
            var best = -1.0;
            for (var t = 1u; t <= steps; t = t + 1u) {
                let stepPixels = (f32(t) - offset) / f32(steps) * radiusPixels;
                let sampleUv = uv + dir * stepPixels * ao.fullSize.zw;
                if (any(sampleUv < vec2<f32>(0.0)) || any(sampleUv > vec2<f32>(1.0))) {
                    break;
                }
                let sampleDepth = depthAt(sampleUv);
                if (sampleDepth <= 0.0) {
                    continue;
                }
                let sp = viewPosition(sampleUv, sampleDepth);
                let delta = sp - p;
                let dist = length(delta);
                if (dist < 1e-5 || dot(delta, n) <= occluderBias + dist * facetTilt) {
                    continue;
                }
                let cosH = dot(delta / dist, v);
                // Range check: an occluder further away than the radius fades out instead of
                // stopping abruptly, which is what stops the halo around distant silhouettes.
                let falloff = clamp(1.0 - (dist - radius) / max(radius, 1e-4), 0.0, 1.0);
                best = max(best, mix(-1.0, cosH, falloff));
            }
            if (side == 0u) {
                horizons.x = best;
            } else {
                horizons.y = best;
            }
        }
        let h0 = nAngle + max(-acos(clamp(horizons.x, -1.0, 1.0)) - nAngle, -PI * 0.5);
        let h1 = nAngle + min(acos(clamp(horizons.y, -1.0, 1.0)) - nAngle, PI * 0.5);
        let sinN = sin(nAngle);
        let cosNa = cos(nAngle);
        let arc0 = -cos(2.0 * h0 - nAngle) + cosNa + 2.0 * h0 * sinN;
        let arc1 = -cos(2.0 * h1 - nAngle) + cosNa + 2.0 * h1 * sinN;
        visibility = visibility + projLength * 0.25 * (arc0 + arc1);
        let bentAngle = (h0 + h1) * 0.5;
        bent = bent + (v * cos(bentAngle) + tangent * sin(bentAngle)) * projLength;
    }
    visibility = clamp(visibility / f32(slices), 0.0, 1.0);
    // The distance fade (rendering/ao_renderer.hpp aoDistanceFade): toward no occlusion with view depth, so a far field
    // of small steps does not read as creases everywhere. Off (end <= start) leaves `visibility` untouched.
    if (ao.fade.y > ao.fade.x) {
        let t = clamp((depth - ao.fade.x) / (ao.fade.y - ao.fade.x), 0.0, 1.0);
        visibility = mix(visibility, 1.0, t * t * (3.0 - 2.0 * t));
    }
    // Each slice contributes the part of the normal that lies in its own plane, and every one of
    // those planes contains the view vector, so the sum systematically loses the part of the normal
    // perpendicular to the view: a bent normal built this way leans toward the camera even where
    // nothing is occluding anything. On an unoccluded convex surface that is plainly wrong -- there
    // is nothing for the normal to bend around -- and it shows up as the underside of a ball
    // gathering more sky than its top. So the bend is brought in in proportion to the visibility
    // actually lost, which is what a bent normal means: no occlusion, no bend.
    let normalWorld = viewToWorldDirection(n);
    var bentWorld = normalWorld;
    if (dot(bent, bent) > 1e-8) {
        let bendAmount = clamp(1.0 - visibility, 0.0, 1.0);
        bentWorld = normalize(mix(normalWorld, normalize(viewToWorldDirection(normalize(bent))), bendAmount));
    }
    return vec4<f32>(octEncode(bentWorld), visibility, depth);
}

// ADR-2218: the stateless resolve. A 5x5 neighbourhood of the raw occlusion, each tap kept only when it is on the
// same surface (the history pass's own depth test), visibility averaged and bent normals summed and renormalised.
// It reads this frame's raw AO and nothing else, so the result is a function of the frame alone.
fn spatialResolve(texel: vec2<i32>, current: vec4<f32>) -> vec4<f32> {
    let depth = current.a;
    if (depth <= 0.0) {
        return current;
    }
    let tolerance = max(depth * 0.06, ao.temporal.w);
    var visibility = 0.0;
    var bent = vec3<f32>(0.0);
    var weight = 0.0;
    for (var y = -2; y <= 2; y = y + 1) {
        for (var x = -2; x <= 2; x = x + 1) {
            let c = clamp(texel + vec2<i32>(x, y), vec2<i32>(0), vec2<i32>(ao.sizes.xy) - vec2<i32>(1));
            let s = textureLoad(aoRaw, c, 0);
            if (s.a <= 0.0 || abs(s.a - depth) > tolerance) {
                continue;
            }
            visibility = visibility + s.b;
            bent = bent + octDecode(s.rg);
            weight = weight + 1.0;
        }
    }
    if (weight <= 0.0) {
        return current;
    }
    let n = select(octDecode(current.rg), normalize(bent), dot(bent, bent) > 1e-12);
    return vec4<f32>(octEncode(n), visibility / weight, depth);
}

@fragment
fn fs_temporal(in: FsIn) -> @location(0) vec4<f32> {
    let uv = in.uv;
    let texel = vec2<i32>(clamp(uv * ao.sizes.xy, vec2<f32>(0.0), ao.sizes.xy - vec2<f32>(1.0)));
    let current = textureLoad(aoRaw, texel, 0);
    if (ao.fade.z > 0.5) {
        return spatialResolve(texel, current);
    }
    if (ao.temporal.z < 0.5) {
        return current;
    }
    // Neighbourhood of the new frame: the history is clamped into it, which removes the ghosting
    // reprojection alone would leave behind a moving object.
    var lo = current;
    var hi = current;
    for (var y = -1; y <= 1; y = y + 1) {
        for (var x = -1; x <= 1; x = x + 1) {
            let c = clamp(texel + vec2<i32>(x, y), vec2<i32>(0), vec2<i32>(ao.sizes.xy) - vec2<i32>(1));
            let s = textureLoad(aoRaw, c, 0);
            lo = min(lo, s);
            hi = max(hi, s);
        }
    }
    let depth = current.a;
    if (depth <= 0.0) {
        return current;
    }
    // Where this point was last frame, from the camera motion (the AO pass runs before the
    // velocity target exists, so the reprojection uses the previous view-projection).
    let world = viewToWorldPoint(viewPosition(uv, depth));
    let prevClip = frame.prevViewProj * vec4<f32>(world, 1.0);
    if (prevClip.w <= 0.0) {
        return current;
    }
    let prevNdc = prevClip.xy / prevClip.w;
    if (any(abs(prevNdc) > vec2<f32>(1.0))) {
        return current;
    }
    let prevUv = vec2<f32>(prevNdc.x * 0.5 + 0.5, 0.5 - prevNdc.y * 0.5);
    let prevTexel = vec2<i32>(clamp(prevUv * ao.sizes.xy, vec2<f32>(0.0), ao.sizes.xy - vec2<f32>(1.0)));
    var history = textureLoad(aoHistory, prevTexel, 0);
    // A history sample from a different surface is worthless: reject it by depth.
    if (history.a <= 0.0 || abs(history.a - depth) > max(depth * 0.06, ao.temporal.w)) {
        return current;
    }
    history = clamp(history, lo, hi);
    let blend = clamp(ao.temporal.y, 0.02, 1.0);
    var out = mix(history, current, blend);
    out.a = depth;
    return out;
}
