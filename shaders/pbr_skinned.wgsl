// Skinned entities (ADR-086). The whole of this file is the *vertex* stage: it includes pbr.wgsl
// unchanged, so `fs_main` and `fs_depth` -- and therefore every line of shading in pbr_shade.wgsl
// -- are literally the same code the static pipeline runs. A skinned surface and a static one with
// the same material cannot diverge, because there is nothing here for them to diverge in.
//
// The joint palette is a read-only storage buffer at group(1) binding(1), bound with a dynamic
// offset to this draw's rig. One rig's slice holds its matrices twice: the current pose first, then
// the pose the rig was drawn with last frame, which is what the velocity target needs so a running
// character's limbs blur along their own motion instead of the body's. `object.ids.w` carries the
// joint count, so the second half starts at `jointCount`.
#include "pbr.wgsl"

@group(1) @binding(1) var<storage, read> jointMatrices: array<mat4x4<f32>>;
// Morph targets: every morphing mesh's offsets end to end, a (position, normal) pair of vec4s per vertex per target.
@group(1) @binding(3) var<storage, read> morphDeltas: array<vec4<f32>>;

struct SkinnedVertexIn {
    @builtin(vertex_index) vertex: u32,
    @location(0) position: vec3<f32>,
    @location(1) normal: vec3<f32>,
    @location(2) uv: vec2<f32>,
    @location(3) joints: vec4<u32>,
    @location(4) weights: vec4<f32>,
};

struct Morphed {
    position: vec3<f32>,
    normal: vec3<f32>,
};

// A morphing mesh's vertex in bind space: the rest position and normal plus each active target's offsets times its
// weight. `record` is a mat4 in this rig's slice holding up to eight (target, weight) pairs, the largest |weight|
// first and unused pairs zero, so the loop ends at the first zero weight; `object.morph` says where the mesh's offsets
// start and how many vertices a target has. With no active target the vertex is returned exactly as it came, so a
// mesh at zero weights draws the bits it would with no morph targets at all.
fn morphVertex(vertex: u32, position: vec3<f32>, normal: vec3<f32>, record: u32) -> Morphed {
    let base = u32(object.morph.x + 0.5);
    let vertices = u32(object.morph.y + 0.5);
    var p = position;
    var n = normal;
    var moved = false;
    for (var i = 0u; i < 8u; i = i + 1u) {
        let pair = jointMatrices[record][i / 2u];
        let odd = (i & 1u) == 1u;
        let w = select(pair.y, pair.w, odd);
        if (w == 0.0) {
            break;
        }
        let which = u32(select(pair.x, pair.z, odd) + 0.5);
        let at = base + 2u * (which * vertices + vertex);
        p = p + w * morphDeltas[at].xyz;
        n = n + w * morphDeltas[at + 1u].xyz;
        moved = true;
    }
    if (moved) {
        let len = length(n);
        n = select(normal, n / len, len > 1.0e-12);
    }
    return Morphed(p, n);
}

// The linear blend of four joint matrices. `base` selects the current palette (0) or the previous
// frame's (jointCount). Weights are normalised on import; a vertex that still arrives weightless
// falls back to the identity so it stays in the bind pose rather than collapsing to the origin.
fn skinMatrix(base: u32, count: u32, joints: vec4<u32>, weights: vec4<f32>) -> mat4x4<f32> {
    let total = weights.x + weights.y + weights.z + weights.w;
    if (count == 0u || total < 1.0e-5) {
        return mat4x4<f32>(vec4<f32>(1.0, 0.0, 0.0, 0.0), vec4<f32>(0.0, 1.0, 0.0, 0.0),
                           vec4<f32>(0.0, 0.0, 1.0, 0.0), vec4<f32>(0.0, 0.0, 0.0, 1.0));
    }
    let last = count - 1u;
    let i = vec4<u32>(min(joints.x, last), min(joints.y, last), min(joints.z, last), min(joints.w, last));
    let w = weights / total;
    return w.x * jointMatrices[base + i.x] + w.y * jointMatrices[base + i.y] +
           w.z * jointMatrices[base + i.z] + w.w * jointMatrices[base + i.w];
}

@vertex
fn vs_skinned(in: SkinnedVertexIn) -> VertexOut {
    let count = u32(max(object.ids.w, 0.0) + 0.5);
    let skin = skinMatrix(0u, count, in.joints, in.weights);
    let prevSkin = skinMatrix(count, count, in.joints, in.weights);

    // Morph targets first, in bind space, then the skin: a character's face blends its shapes and then turns with
    // the head. Last frame's shape comes from last frame's record (the next mat4), for the velocity target.
    var position = in.position;
    var normal = in.normal;
    var prevPosition = in.position;
    if (object.morph.w > 0.5) {
        let record = u32(object.morph.z + 0.5);
        let now = morphVertex(in.vertex, in.position, in.normal, record);
        position = now.position;
        normal = now.normal;
        prevPosition = morphVertex(in.vertex, in.position, in.normal, record + 1u).position;
    }

    var out: VertexOut;
    let posed = skin * vec4<f32>(position, 1.0);
    var world = object.model * posed;
    var prevWorld = object.prevModel * (prevSkin * vec4<f32>(prevPosition, 1.0));
    // ADR-2124: a Shockwave's fronts through the world push the character too (uniform branch)
    if (frame.pulseInfo.x > 0.5) {
        world = vec4<f32>(world.xyz + pulseOffset(world.xyz, false), world.w);
        prevWorld = vec4<f32>(prevWorld.xyz + pulseOffset(prevWorld.xyz, true), prevWorld.w);
    }
    out.clip = frame.viewProj * world;
    out.worldPos = world.xyz;
    // The joint blend is affine and, for a rig without non-uniform scale in it, rigid: its upper
    // 3x3 rotates the normal correctly and the object's own normal matrix finishes the job.
    let skinRot = mat3x3<f32>(skin[0].xyz, skin[1].xyz, skin[2].xyz);
    out.normal = normalize((object.normalMatrix * vec4<f32>(skinRot * normal, 0.0)).xyz);
    out.uv = in.uv;
    // The ADR-030 `localPosition` material input stays in *bind* space deliberately: a pattern
    // authored on the surface should travel with the surface, not swim through it as the character
    // moves.
    out.localPos = in.position;
    out.prevClip = frame.prevViewProj * prevWorld;
    return out;
}
