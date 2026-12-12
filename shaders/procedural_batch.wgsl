// ADR-2510: the Draft city's batched draws. Not a module of its own: `ProceduralRenderer` appends this file to
// procedural.wgsl (or to its compiled-materials splice) with two substitutions, and only for the batch pipelines, so the
// modules every other draw uses are the files as they are:
//   - common.wgsl's `@group(1) @binding(0) var<uniform> object: ObjectUniforms;` becomes a private copy, filled from
//     `batchObjects` below at the start of each batch entry: the same per-object slot buffer the ordinary draws read
//     at a dynamic offset, read here at a per-record index instead;
//   - `fs_proc_unlit` loses its `@fragment` and is renamed `procShadeUnlitBatch`, so the unlit entry can call it.
//
// A batch draw is `DrawIndexed(indexCount, records, firstIndex, baseVertex, firstInstance)`: the mesh is a range of the
// batch's shared vertex and index buffers, and `instance_index` (which counts from firstInstance) addresses the member's
// records in the batch's record buffer (`instances`, binding 1). `batchRecordMember` gives the procedural object a record
// belongs to, `batchMembers` that object's source matrices and `batchSlots` its object slot this frame. Members are mesh objects
// with no deformer, wind, effect lane, emissive field or living chroma and an opaque material (the renderer's
// `batchEligible`), so the vertex chain is the plain one (ADR-2237): instance, then object, then the shockwave push.
// That is the same arithmetic `procVertex` does for such an object, with `nRef` as the normal (ADR-1591).

struct BatchObjectSlot {
    o: ObjectUniforms,          // 576 bytes
    pad: array<vec4<f32>, 12>,  // to the 768-byte slot stride (SceneRenderer::kObjectStride)
};

struct BatchMember {
    source: mat4x4<f32>,        // proc.sourceMatrix of the object
    sourceNormal: mat4x4<f32>,  // proc.sourceNormalMatrix
};

@group(1) @binding(0) var<storage, read> batchObjects: array<BatchObjectSlot>;
@group(1) @binding(9) var<storage, read> batchMembers: array<BatchMember>;
@group(1) @binding(10) var<storage, read> batchRecordMember: array<u32>;
@group(1) @binding(11) var<storage, read> batchSlots: array<u32>; // the object's uniform slot this frame

struct BatchVertexOut {
    @invariant @builtin(position) clip: vec4<f32>,
    @location(0) worldPos: vec3<f32>,
    @location(1) normal: vec3<f32>,
    @location(2) uv: vec2<f32>,
    @location(3) instColor: vec4<f32>,
    @location(4) instEmissive: vec4<f32>,
    @location(5) localPos: vec3<f32>,
    @location(6) instRandom: vec4<f32>,
    @location(7) instIndex: f32,
    @location(8) prevClip: vec4<f32>,
    @location(9) @interpolate(flat) variation: vec2<f32>,
    @location(10) @interpolate(flat) instSides: f32,
    @location(11) @interpolate(flat) tileCentre: vec4<f32>,
    @location(12) @interpolate(flat) slot: u32,
};

fn batchToProc(in: BatchVertexOut) -> ProcVertexOut {
    var out: ProcVertexOut;
    out.clip = in.clip;
    out.worldPos = in.worldPos;
    out.normal = in.normal;
    out.uv = in.uv;
    out.instColor = in.instColor;
    out.instEmissive = in.instEmissive;
    out.localPos = in.localPos;
    out.instRandom = in.instRandom;
    out.instIndex = in.instIndex;
    out.prevClip = in.prevClip;
    out.variation = in.variation;
    out.instSides = in.instSides;
    out.tileCentre = in.tileCentre;
    return out;
}

fn batchVertex(in: VertexIn, record: u32, depthOnly: bool) -> BatchVertexOut {
    let inst = instances[record];
    let objectIndex = batchRecordMember[record];
    let member = batchMembers[objectIndex];
    let slot = batchSlots[objectIndex];
    let model = batchObjects[slot].o.model;
    var out: BatchVertexOut;
    out.slot = slot;
    out.tileCentre = vec4<f32>(0.0);
    out.uv = in.uv;
    out.instColor = inst.color;
    out.instEmissive = inst.emissive;
    var variation = vec2<f32>(0.0, 1.0);
    if (proc.chroma.w > 0.5) {
        variation = emissionVariationOf(batchObjects[slot].o.emissive.rgb, inst.emissive.rgb);
    }
    out.variation = variation;
    out.localPos = in.position;
    out.instRandom = inst.random;
    out.instIndex = inst.scale.w;
    out.instSides = inst.position.w;

    let srcPos = (member.source * vec4<f32>(in.position, 1.0)).xyz;
    let srcNormal = (member.sourceNormal * vec4<f32>(in.normal, 0.0)).xyz;
    let n = normalize(select(srcNormal, in.normal, dot(srcNormal, srcNormal) < 1e-20));
    let s = inst.scale.xyz;
    let safeScale = select(s, vec3<f32>(1.0), abs(s) < vec3<f32>(1e-8));
    let nInst = quatRotate(inst.rotation, n / safeScale);
    let local = instancePoint(inst, srcPos);
    var p0 = (model * vec4<f32>(local, 1.0)).xyz;
    let pulsing = frame.pulseInfo.x > 0.5;
    let p0Pulse = p0;
    if (pulsing) {
        p0 = p0 + pulseOffset(p0, false);
    }
    out.clip = frame.viewProj * vec4<f32>(p0, 1.0);
    out.worldPos = p0;
    if (depthOnly) {
        out.normal = vec3<f32>(0.0, 1.0, 0.0);
        out.prevClip = out.clip;
        return out;
    }
    out.normal = normalize((batchObjects[slot].o.normalMatrix * vec4<f32>(nInst, 0.0)).xyz);
    if (frame.styledGround.w > 0.5) {
        out.prevClip = out.clip; // no velocity target this frame (ADR-1492)
        return out;
    }
    var pPrev = (batchObjects[slot].o.prevModel * vec4<f32>(local, 1.0)).xyz;
    if (pulsing) {
        pPrev = pPrev + pulseOffset(p0Pulse, true);
    }
    out.prevClip = frame.prevViewProj * vec4<f32>(pPrev, 1.0);
    return out;
}

@vertex
fn vs_proc_batch(in: VertexIn, @builtin(instance_index) record: u32) -> BatchVertexOut {
    return batchVertex(in, record, false);
}

// The depth prepass and the shadow views. Members are opaque and carry no effect lane, so the depth entry has no
// fragment work (fs_proc_depth's mask and clip are never taken) and the pipeline has no fragment stage.
@vertex
fn vs_proc_batch_depth(in: VertexIn, @builtin(instance_index) record: u32) -> @invariant @builtin(position) vec4<f32> {
    return batchVertex(in, record, true).clip;
}

@fragment
fn fs_proc_batch(in: BatchVertexOut, @builtin(front_facing) frontFacing: bool) -> SceneOut {
    object = batchObjects[in.slot].o;
    return procShade(batchToProc(in), frontFacing);
}

@fragment
fn fs_proc_batch_unlit(in: BatchVertexOut, @builtin(front_facing) frontFacing: bool) -> SceneOut {
    object = batchObjects[in.slot].o;
    return procShadeUnlitBatch(batchToProc(in), frontFacing);
}
