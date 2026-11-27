// Traced-opaque mode (ADR-2254): a path-traced frame takes the place of the raster's opaque surfaces.
//
// Two full-screen passes, both reading the traced frame (rendering/traced_frame.hpp) by texel:
//
//   fs_traced_depth -- in the depth prepass, instead of the opaque, procedural and SDF draws: the hardware depth of the
//                      traced surface, from its view depth through the frame's own projection (`frame.depthRange`, the
//                      exact inverse of `linearViewDepth`), so the linear depth, the Hi-Z pyramid, GTAO, the shadow
//                      mask, the volume composite (which reads this depth and `invViewProj`) and every blended draw
//                      test against the traced surface. A miss is discarded and the depth stays at the clear, 1.0,
//                      where the sky pass draws.
//   fs_traced_color -- in the scene pass, instead of the opaque draws: the five scene targets (ADR-035). The colour is
//                      the traced radiance through the raster's own surface fog, `applyFog` (common.wgsl, ADR-705),
//                      at the world position rebuilt from the view depth along the camera's own ray -- the same
//                      function the lit shader ends with, so the two agree by construction. Misses get no surface fog,
//                      as in the raster: the sky fogs itself.
//
// A surface nearer than the camera's near plane or beyond its far plane is discarded, as the raster clips it.
#include "common.wgsl"

@group(1) @binding(0) var tracedRadiance: texture_2d<f32>; // rgb radiance, a view depth (<= 0: miss)
@group(1) @binding(1) var tracedNormal: texture_2d<f32>;   // xyz world normal, w roughness
@group(1) @binding(2) var tracedEmission: texture_2d<f32>; // rgb first-hit emission
@group(1) @binding(3) var tracedIds: texture_2d<u32>;      // packIds(object, material)

struct TracedIn {
    @builtin(position) clip: vec4<f32>,
};

@vertex
fn vs_traced(@builtin(vertex_index) index: u32) -> TracedIn {
    var positions = array<vec2<f32>, 3>(vec2<f32>(-1.0, -1.0), vec2<f32>(3.0, -1.0), vec2<f32>(-1.0, 3.0));
    var out: TracedIn;
    out.clip = vec4<f32>(positions[index], 0.0, 1.0);
    return out;
}

// The hardware depth whose `linearViewDepth` is `viewDepth`: linearViewDepth(d) = A / ((1 - d) + B).
fn tracedHardwareDepth(viewDepth: f32) -> f32 {
    return 1.0 + frame.depthRange.y - frame.depthRange.x / viewDepth;
}

// The traced surface's world position: the camera ray through the pixel's centre, scaled so its forward component is
// the view depth (cameraViewRay's basis, unnormalised).
fn tracedWorldPosition(fragCoord: vec2<f32>, viewDepth: f32) -> vec3<f32> {
    let uv = fragCoord * frame.targetSize.zw;
    let ndc = vec2<f32>(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    let ray = frame.cameraForward.xyz + (ndc.x * frame.cameraRight.w) * frame.cameraRight.xyz +
              (ndc.y * frame.cameraUp.w) * frame.cameraUp.xyz;
    return frame.cameraPos.xyz + ray * viewDepth;
}

// The pixel's hardware depth, or a negative number when the raster would draw nothing of a surface here.
fn tracedDepthAt(texel: vec2<i32>) -> f32 {
    let viewDepth = textureLoad(tracedRadiance, texel, 0).a;
    if (viewDepth <= 0.0) {
        return -1.0;
    }
    let d = tracedHardwareDepth(viewDepth);
    if (d < 0.0 || d >= 1.0) {
        return -1.0; // clipped by the near or far plane
    }
    return d;
}

@fragment
fn fs_traced_depth(in: TracedIn) -> @builtin(frag_depth) f32 {
    let d = tracedDepthAt(vec2<i32>(in.clip.xy));
    if (d < 0.0) {
        discard;
    }
    return d;
}

@fragment
fn fs_traced_color(in: TracedIn) -> SceneOut {
    let texel = vec2<i32>(in.clip.xy);
    if (tracedDepthAt(texel) < 0.0) {
        discard;
    }
    let rd = textureLoad(tracedRadiance, texel, 0);
    let nr = textureLoad(tracedNormal, texel, 0);
    let e = textureLoad(tracedEmission, texel, 0).rgb;
    let worldPos = tracedWorldPosition(in.clip.xy, rd.a);
    var out: SceneOut;
    out.color = vec4<f32>(applyFog(rd.rgb, worldPos), 1.0);
    // flags: 1 = lit surface, 2 = emissive (common.wgsl packNormalRoughness)
    let emissive = select(0.0, 2.0, any(e > vec3<f32>(0.0)));
    out.normalRoughness = packNormalRoughness(nr.xyz, nr.w, 1.0 + emissive);
    // The camera's motion at the traced point (the trace carries no previous frame): what a static surface's velocity
    // is in the raster, through the same function.
    out.velocity = screenVelocityAt(in.clip, frame.prevViewProj * vec4<f32>(worldPos, 1.0));
    out.emission = vec4<f32>(e, 1.0); // the raster's entities and procedurals carry bloom weight 1 (object.ids.z)
    out.ids = textureLoad(tracedIds, texel, 0).r;
    return out;
}
