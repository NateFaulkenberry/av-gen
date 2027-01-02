// ADR-2100: Cloud Environment v2 -- the temporal resolve and the depth-aware upsample (rendering::CloudRenderer).
//
// fs_cloud_resolve (at the march's resolution): last frame's accumulated cloud, reprojected through the view-
// projection it was drawn with at this pixel's cloud distance (the sky's far distance where there is no cloud, which
// reduces to the camera's rotation), clamped to the box of this frame's 3x3 neighbourhood so a moved or newly
// uncovered cloud cannot ghost, and blended by the history weight. Weight 0 (no history) passes the march through.
//
// fs_cloud_composite (at the frame's resolution): the four march texels around the pixel, weighted bilinearly and by
// how well the scene depth each was cut against matches this pixel's own, so cloud cut at a tower's edge does not
// smear over the tower or leave a halo of sky beside it. Premultiplied, over HDR.

#include "common.wgsl"

struct CloudUniforms {
    light: vec4<f32>,
    lightColor: vec4<f32>,
    ambientTop: vec4<f32>,
    ambientBottom: vec4<f32>,
    warm: vec4<f32>,
    warmColor: vec4<f32>,
    haze: vec4<f32>,
    march: vec4<f32>,
    march2: vec4<f32>,
    sea: vec4<f32>,
    sea2: vec4<f32>,
    sea3: vec4<f32>,
    sea4: vec4<f32>,
    sea5: vec4<f32>,
    sea6: vec4<f32>,
    boxMin: vec4<f32>,
    boxMax: vec4<f32>,
    grid: vec4<f32>,
    grid2: vec4<f32>,
    drift: vec4<f32>,
    frameInfo: vec4<f32>,
    prevViewProj: mat4x4<f32>,
    glows: array<vec4<f32>, 64>, // 2 x kMaxCloudGlows (ADR-2104: 24; ADR-2107: 32)
    beams: array<vec4<f32>, 72>, // 3 x kMaxCloudBeamArms (ADR-2121: 24)
    beamInfo: vec4<f32>,
    halo: vec4<f32>,
    haloColor: vec4<f32>,
};

@group(0) @binding(1) var<uniform> cu: CloudUniforms;
// resolve: 2 = this frame's march colour, 3 = its depth, 4 = the history, 5 = a clamping sampler
// composite: 2 = the resolved colour, 3 = the march depth, 4 = the frame's linear depth
@group(0) @binding(2) var cloudColour: texture_2d<f32>;
@group(0) @binding(3) var cloudMarchDepth: texture_2d<f32>;
@group(0) @binding(4) var cloudAux: texture_2d<f32>;
@group(0) @binding(5) var cloudClamp: sampler;

struct VsOut {
    @builtin(position) clip: vec4<f32>,
};

// ADR-3461: a lightning flash lights the cloud that covers this pixel, most toward the strike. Added here rather than
// in the march, so that the clouds' history does not smear the flash across frames.
fn cloudFlash(pixel: vec2<f32>, size: vec2<f32>, cover: f32) -> vec3<f32> {
    let uv = pixel / size;
    let ray = cameraViewRay(vec2<f32>(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0));
    return flashSkyRadiance(ray) * (2.0 * cover);
}

@vertex
fn vs_cloud_fullscreen(@builtin(vertex_index) index: u32) -> VsOut {
    var positions = array<vec2<f32>, 3>(vec2<f32>(-1.0, -1.0), vec2<f32>(3.0, -1.0), vec2<f32>(-1.0, 3.0));
    var out: VsOut;
    out.clip = vec4<f32>(positions[index], 0.0, 1.0);
    return out;
}

@fragment
fn fs_cloud_resolve(in: VsOut) -> @location(0) vec4<f32> {
    let size = vec2<i32>(textureDimensions(cloudColour, 0));
    let ip = vec2<i32>(in.clip.xy);
    let cur = textureLoad(cloudColour, ip, 0);
    let weight = cu.frameInfo.y;
    if (weight <= 0.0) {
        return cur;
    }
    var lo = cur;
    var hi = cur;
    // ADR-2108: the march's per-pixel jitter is interleaved gradient noise, a fixed spatial pattern; blending 15 % of
    // the raw frame each frame left that pattern on screen as a stipple wherever the samples disagree (soft cloud over
    // lit cloud). Its 3x3 neighbourhood is evenly spread by design, so the frame's contribution is a tent average over
    // the neighbours cut against the same scene depth (a tower's edge is not averaged with the sky beside it).
    let zc = textureLoad(cloudMarchDepth, ip, 0).g;
    var sum = cur * 4.0;
    var wsum = 4.0;
    var m1 = cur;        // ADR-2111: the neighbourhood's moments, for a variance clip of the history
    var m2 = cur * cur;
    for (var dy = -1; dy <= 1; dy = dy + 1) {
        for (var dx = -1; dx <= 1; dx = dx + 1) {
            if (dx == 0 && dy == 0) {
                continue;
            }
            let q = clamp(ip + vec2<i32>(dx, dy), vec2<i32>(0), size - vec2<i32>(1));
            let c = textureLoad(cloudColour, q, 0);
            lo = min(lo, c);
            hi = max(hi, c);
            m1 = m1 + c;
            m2 = m2 + c * c;
            let zq = textureLoad(cloudMarchDepth, q, 0).g;
            if (abs(zq - zc) <= 0.08 * max(zc, 1.0)) {
                let w = select(1.0, 2.0, dx == 0 || dy == 0);
                sum = sum + c * w;
                wsum = wsum + w;
            }
        }
    }
    let curF = sum / wsum;
    let uv = in.clip.xy / vec2<f32>(size);
    let ndc = vec2<f32>(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    let rd = cameraViewRay(ndc);
    let tc = textureLoad(cloudMarchDepth, ip, 0).r;
    let t = select(1.0e5, tc, tc > 0.0);
    let world = frame.cameraPos.xyz + rd * t;
    let pc = cu.prevViewProj * vec4<f32>(world, 1.0);
    if (pc.w <= 1e-4) {
        return cur;
    }
    let pn = pc.xy / pc.w;
    let puv = vec2<f32>(pn.x * 0.5 + 0.5, 0.5 - pn.y * 0.5);
    if (any(puv < vec2<f32>(0.0)) || any(puv > vec2<f32>(1.0))) {
        return cur;
    }
    // ADR-2111: the history is clipped to the neighbourhood's mean +- 1.25 sigma (inside its min/max), not to the
    // min/max alone: where a cloud came out from behind a nearer one, the min/max box held the frame's jittered
    // extremes and the history was snapped to one or the other per pixel -- a stipple that took five frames to settle
    let mean = m1 / 9.0;
    let sigma = sqrt(max(m2 / 9.0 - mean * mean, vec4<f32>(0.0)));
    let vlo = max(lo, mean - 1.25 * sigma);
    let vhi = min(hi, mean + 1.25 * sigma);
    let hist = clamp(textureSampleLevel(cloudAux, cloudClamp, puv, 0.0), vlo, vhi);
    return mix(curF, hist, weight);
}

@fragment
fn fs_cloud_composite(in: VsOut) -> @location(0) vec4<f32> {
    let msize = vec2<i32>(textureDimensions(cloudColour, 0));
    let fsize = vec2<f32>(textureDimensions(cloudAux, 0));
    let ipf = vec2<i32>(in.clip.xy);
    let z = textureLoad(cloudAux, ipf, 0).r;
    let mp = in.clip.xy / fsize * vec2<f32>(msize) - 0.5;
    let m0 = vec2<i32>(floor(mp));
    let fr = mp - floor(mp);
    var acc = vec4<f32>(0.0);
    var wsum = 0.0;
    var best = vec4<f32>(0.0);
    var bestErr = 1e30;
    for (var k = 0; k < 4; k = k + 1) {
        let o = vec2<i32>(k & 1, k >> 1);
        let q = clamp(m0 + o, vec2<i32>(0), msize - vec2<i32>(1));
        let c = textureLoad(cloudColour, q, 0);
        let zh = textureLoad(cloudMarchDepth, q, 0).g;
        let err = abs(zh - z) / max(z, 1.0);
        let bx = select(1.0 - fr.x, fr.x, o.x == 1);
        let by = select(1.0 - fr.y, fr.y, o.y == 1);
        let w = bx * by * (1.0 - smoothstep(0.0, 0.08, err)) + 1e-5 * bx * by;
        acc = acc + c * w;
        wsum = wsum + w;
        if (err < bestErr) {
            bestErr = err;
            best = c;
        }
    }
    var c = best;
    if (wsum > 1e-3) {
        c = acc / wsum;
    }
    if (c.a < 1.0 / 1024.0 && max(c.r, max(c.g, c.b)) < 1e-6) { // ADR-2102: light with no cover (beams, halo)
        discard;
    }
    return vec4<f32>(c.rgb + cloudFlash(in.clip.xy, fsize, c.a), c.a);
}

// ADR-3446: the composite over a frame that holds see-through surfaces. They write no depth, so the march is not cut
// at them and the plain composite paints cloud that is far behind a waterfall over it. `seeColour` is the see-through
// surfaces alone (premultiplied W, coverage a) and `seeDepth` the nearest one's view distance. With f = 0 where the
// cloud (premultiplied C, alpha) is in front of the surface and 1 where it is behind, the frame F becomes
//   C (1 - f a) + f alpha W + (1 - alpha) F
// which for f = 1 is exactly the surface over (cloud over what is behind it), for f = 0 the plain composite, and a
// blend of the two while the cloud's distance is about the surface's.
@group(0) @binding(6) var seeColour: texture_2d<f32>;
@group(0) @binding(7) var seeDepth: texture_2d<f32>;

@fragment
fn fs_cloud_composite_see(in: VsOut) -> @location(0) vec4<f32> {
    let msize = vec2<i32>(textureDimensions(cloudColour, 0));
    let fsize = vec2<f32>(textureDimensions(cloudAux, 0));
    let ipf = vec2<i32>(in.clip.xy);
    let z = textureLoad(cloudAux, ipf, 0).r;
    let mp = in.clip.xy / fsize * vec2<f32>(msize) - 0.5;
    let m0 = vec2<i32>(floor(mp));
    let fr = mp - floor(mp);
    var acc = vec4<f32>(0.0);
    var wsum = 0.0;
    var best = vec4<f32>(0.0);
    var bestErr = 1e30;
    var dist = 0.0; // the cloud's distance, weighted as its colour is and by each texel's cover
    var dweight = 0.0;
    for (var k = 0; k < 4; k = k + 1) {
        let o = vec2<i32>(k & 1, k >> 1);
        let q = clamp(m0 + o, vec2<i32>(0), msize - vec2<i32>(1));
        let c = textureLoad(cloudColour, q, 0);
        let md = textureLoad(cloudMarchDepth, q, 0).rg;
        let err = abs(md.g - z) / max(z, 1.0);
        let bx = select(1.0 - fr.x, fr.x, o.x == 1);
        let by = select(1.0 - fr.y, fr.y, o.y == 1);
        let w = bx * by * (1.0 - smoothstep(0.0, 0.08, err)) + 1e-5 * bx * by;
        acc = acc + c * w;
        wsum = wsum + w;
        if (md.r > 0.0) {
            let dw = max(w * c.a, 1e-9);
            dist = dist + md.r * dw;
            dweight = dweight + dw;
        }
        if (err < bestErr) {
            bestErr = err;
            best = c;
        }
    }
    var c = best;
    if (wsum > 1e-3) {
        c = acc / wsum;
    }
    let s = textureLoad(seeColour, ipf, 0); // premultiplied, over nothing: it is not in the frame yet
    let a = clamp(s.a, 0.0, 1.0);
    if (a <= 0.0) {
        if (c.a < 1.0 / 1024.0 && max(c.r, max(c.g, c.b)) < 1e-6) {
            discard;
        }
        return c;
    }
    let axial = textureLoad(seeDepth, ipf, 0).r;
    var f = 0.0; // how far the surface is in front of the cloud
    if (axial < 1.0e6 && dweight > 0.0) {
        let ndc = vec2<f32>(in.clip.x / fsize.x * 2.0 - 1.0, 1.0 - in.clip.y / fsize.y * 2.0);
        let fwd = max(dot(cameraViewRay(ndc), frame.cameraForward.xyz), 1e-3);
        let surface = axial / fwd;
        f = smoothstep(0.9 * surface, 1.1 * surface, dist / dweight);
    }
    // the cloud over the frame, and the surface over that (cloud behind) or under it (cloud in front), as one "over"
    return vec4<f32>(c.rgb * (1.0 - f * a) + s.rgb * (1.0 - c.a + f * c.a), c.a + a * (1.0 - c.a));
}

// the same layer over the frame with no cloud, for a frame whose clouds were left undrawn
@fragment
fn fs_cloud_see_over(in: VsOut) -> @location(0) vec4<f32> {
    let s = textureLoad(seeColour, vec2<i32>(in.clip.xy), 0);
    return vec4<f32>(s.rgb, clamp(s.a, 0.0, 1.0));
}
