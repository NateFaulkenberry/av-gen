// Ground-truth ambient occlusion (ADR-034), after Jimenez et al. 2016. Two half-resolution passes:
//
//   fs_gtao     occluder search over the linear depth target in `slices` directions, giving the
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

// View-space position of a screen point at view depth `d` (the camera looks down -Z).
fn viewPosition(uv: vec2<f32>, d: f32) -> vec3<f32> {
    let ndc = vec2<f32>(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return vec3<f32>(ndc.x * ao.projection.x * d, ndc.y * ao.projection.y * d, -d);
}

// ADR-3369: every position in the occlusion pass is a full-resolution depth TEXEL and the ray through that texel's own
// centre, never a screen uv. A depth is only true on the ray it was drawn at; put it on another ray and the point
// leaves its surface.
//
// The texel an AO pixel stands on. At half resolution the pixel's centre is exactly on the corner between four texels,
// so `floor(uv * size)` was decided by the last bit of an interpolated uv: some rows and columns of the screen took the
// texel before the corner, others the one after, and a pixel and its own neighbour could land on one texel or two
// apart. Integers have no last bit: (2i + 1) * full / (2 * ao), at any size.
fn aoDepthTexel(clip: vec2<f32>) -> vec2<i32> {
    let full = vec2<u32>(ao.fullSize.xy);
    let texel = (vec2<u32>(clip) * 2u + vec2<u32>(1u)) * full / (vec2<u32>(ao.sizes.xy) * 2u);
    return vec2<i32>(min(texel, full - vec2<u32>(1u)));
}

fn texelUv(texel: vec2<i32>) -> vec2<f32> {
    return (vec2<f32>(texel) + vec2<f32>(0.5)) * ao.fullSize.zw;
}

// The view-space point drawn at one full-resolution texel (which the caller keeps inside the target).
fn texelPosition(texel: vec2<i32>) -> vec3<f32> {
    return viewPosition(texelUv(texel), textureLoad(linearDepth, texel, 0).r);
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
fn depthNormal(texel: vec2<i32>, p: vec3<f32>) -> vec3<f32> {
    // At the frame's edge one neighbour does not exist, and a clamped read of it is `p` itself: a difference of nothing,
    // which would always win as "the closer one". The other side is taken there (ADR-3369).
    let last = vec2<i32>(ao.fullSize.xy) - vec2<i32>(1);
    let left = texelPosition(vec2<i32>(max(texel.x - 1, 0), texel.y));
    let right = texelPosition(vec2<i32>(min(texel.x + 1, last.x), texel.y));
    let down = texelPosition(vec2<i32>(texel.x, max(texel.y - 1, 0)));
    let up = texelPosition(vec2<i32>(texel.x, min(texel.y + 1, last.y)));
    let useLeft = texel.x > 0 && (texel.x == last.x || abs(left.z - p.z) < abs(right.z - p.z));
    let useDown = texel.y > 0 && (texel.y == last.y || abs(down.z - p.z) < abs(up.z - p.z));
    let dx = select(right - p, p - left, useLeft);
    let dy = select(up - p, p - down, useDown);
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
fn prepassViewNormal(texel: vec2<i32>, p: vec3<f32>, depth: f32) -> vec4<f32> {
    let size = textureDimensions(prepassNormal, 0);
    if (size.x <= 1u) {
        return vec4<f32>(0.0);
    }
    let s = textureLoad(prepassNormal, min(texel, vec2<i32>(size) - vec2<i32>(1)), 0);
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

// acos to within 0.4 degrees (Eberly), exact at -1, 0 and 1.
fn acosFast(x: f32) -> f32 {
    let a = abs(x);
    let r = (PI * 0.5 - 0.156583 * a) * sqrt(max(1.0 - a, 0.0));
    return select(PI - r, r, x >= 0.0);
}

// How much of one side of a slice lies between the view vector and a direction whose cosine to it is `c`, 0..1 in the
// slice's own weight (the arc integral of Jimenez et al., over the side's whole).
fn sideFraction(c: f32, cosN: f32, sinN: f32, limit: f32, full: f32) -> f32 {
    let x = clamp(c, -1.0, 1.0);
    let angle = acosFast(x);
    if (angle >= limit) {
        return 1.0;
    }
    let arc = cosN - (2.0 * x * x - 1.0) * cosN - 2.0 * x * sqrt(1.0 - x * x) * sinN + 2.0 * angle * sinN;
    return clamp(0.25 * arc / max(full, 1e-5), 0.0, 1.0);
}

@fragment
fn fs_gtao(in: FsIn) -> @location(0) vec4<f32> {
    let texel = aoDepthTexel(in.clip.xy);
    let depth = textureLoad(linearDepth, texel, 0).r;
    let far = ao.projection.w;
    if (depth <= 0.0 || depth >= far * 0.999) {
        return vec4<f32>(octEncode(vec3<f32>(0.0, 1.0, 0.0)), 1.0, depth);
    }
    let p = viewPosition(texelUv(texel), depth);
    // ADR-1813: the prepass's vertex normal where there is one. The depth buffer still holds the facets, so a sample on
    // this pixel's own facet stands above the smooth normal's tangent plane by its distance times the sine of the angle
    // between the two; that much is the surface itself, not an occluder, and the threshold below rises by it. Where
    // the two normals agree (a flat or smoothly tessellated surface) nothing changes; with no prepass normal, `facetTilt`
    // is 0 and this is exactly the previous code.
    let facetN = depthNormal(texel, p);
    let prepassN = prepassViewNormal(texel, p, depth);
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
    // How deep an occluder is taken to be, along the view: the depth buffer holds only its front. Never as deep as it is
    // far (`depthOfDistance`), or the arc behind a thin bar would pass this point and shut out the whole sky. Both values
    // came nearest to the occlusion of six scenes' own triangles (ADR-3369).
    let maxThickness = radius * 0.6;
    let depthOfDistance = 0.8;
    let slices = max(u32(ao.params.z), 1u);
    let steps = max(u32(ao.params.w), 1u);
    let pixel = in.clip.xy;
    let rotation = aoNoise(pixel, ao.temporal.x);
    let offset = aoNoise(pixel + vec2<f32>(37.0, 17.0), ao.temporal.x);

    var visibility = 0.0;
    var open = 0.0; // what the same slices give with nothing in the way
    var bent = vec3<f32>(0.0);
    for (var s = 0u; s < slices; s = s + 1u) {
        let phi = PI * (f32(s) + rotation) / f32(slices);
        let sliceDir = vec2<f32>(cos(phi), sin(phi));
        // `sliceDir` steps over texels, whose y runs down; the plane it lies in is in view space, whose y runs up. Without
        // the flip an occluder below a point counted as one above it (ADR-3369).
        let planeNormal = normalize(cross(vec3<f32>(sliceDir.x, -sliceDir.y, 0.0), v));
        let tangent = cross(v, planeNormal);
        let projected = n - planeNormal * dot(n, planeNormal);
        let projLength = length(projected);
        if (projLength < 1e-4) {
            continue;
        }
        // Angles in the slice are measured from the view vector toward each side in turn; `cosN` and `sinN` are the normal's
        // on that side. Side 0 is `tangent`'s.
        let cosN = clamp(dot(projected, v) / projLength, -1.0, 1.0);
        let tangentN = dot(projected, tangent) / projLength;
        var bentAngle = 0.0;
        for (var side = 0u; side < 2u; side = side + 1u) {
            let way = select(1.0, -1.0, side == 1u);
            let dir = sliceDir * way;
            let sinN = tangentN * way;
            let nAngle = select(-1.0, 1.0, sinN > 0.0) * acosFast(cosN);
            let limit = PI * 0.5 + nAngle; // where this side meets the surface's own plane
            let full = 0.25 * (2.0 * cosN + (2.0 * nAngle + PI) * sinN);
            // The part of this side that is covered, in 32 sectors of equal weight. An occluder covers from its front to
            // its back, not everything beyond its front, or a railing would darken all the ground seen past it.
            var covered = 0u;
            for (var t = 1u; t <= steps; t = t + 1u) {
                let stepPixels = (f32(t) - offset) / f32(steps) * radiusPixels;
                let sampleTexel = texel + vec2<i32>(floor(dir * stepPixels + vec2<f32>(0.5)));
                if (any(sampleTexel < vec2<i32>(0)) || any(sampleTexel >= vec2<i32>(ao.fullSize.xy))) {
                    break;
                }
                let sp = texelPosition(sampleTexel);
                if (sp.z >= 0.0) {
                    continue;
                }
                let delta = sp - p;
                let dist = length(delta);
                if (dist < 1e-5 || dot(delta, n) <= occluderBias + dist * facetTilt) {
                    continue;
                }
                // Range check: past the radius an occluder counts less and less often, over the dither, instead of
                // stopping abruptly, which is what stops the halo around distant silhouettes.
                let falloff = 1.0 - (dist - radius) / max(radius, 1e-4);
                if (falloff <= fract(offset + f32(t) * 0.618034)) {
                    continue;
                }
                let front = sideFraction(dot(delta / dist, v), cosN, sinN, limit, full);
                let back = sideFraction(dot(normalize(delta - v * min(maxThickness, dist * depthOfDistance)), v), cosN, sinN, limit, full);
                let first = u32(front * 32.0 + 0.5);
                covered = insertBits(covered, 0xFFFFFFFFu, first, max(u32(back * 32.0 + 0.5), first) - first);
            }
            let clear = 1.0 - f32(countOneBits(covered)) / 32.0;
            visibility = visibility + projLength * full * clear;
            open = open + projLength * full;
            bentAngle = bentAngle + 0.5 * way * limit * clear;
        }
        bent = bent + (v * cos(bentAngle) + tangent * sin(bentAngle)) * projLength;
    }
    // ADR-3369: over the slices' own unoccluded sum, not their number. `open / slices` is 1 only on average over every
    // rotation; a pixel has a few slices at one rotation, and for two on a surface seen edge-on it runs from 0.79 to 1.11.
    // Clamped to 1, that left the rotation noise on flat ground as occlusion.
    visibility = select(1.0, clamp(visibility / max(open, 1e-4), 0.0, 1.0), open > 1e-4);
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
    // ADR-3369: the depth belongs to the texel the occlusion pass read, so that texel's point is what moves; the move is
    // then added to this pixel's own place.
    let seenUv = texelUv(aoDepthTexel(in.clip.xy));
    let world = viewToWorldPoint(viewPosition(seenUv, depth));
    let prevClip = frame.prevViewProj * vec4<f32>(world, 1.0);
    if (prevClip.w <= 0.0) {
        return current;
    }
    let prevNdc = prevClip.xy / prevClip.w;
    if (any(abs(prevNdc) > vec2<f32>(1.0))) {
        return current;
    }
    let prevUv = uv + vec2<f32>(prevNdc.x * 0.5 + 0.5, 0.5 - prevNdc.y * 0.5) - seenUv;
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
