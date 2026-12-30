// Procedural geometry (ADR-023): one source mesh drawn `instanceCount` times; the vertex stage
// reads its InstanceRecord from a storage buffer by instance_index, runs the deformer stack and
// recomputes the normal by finite differences of the whole chain; the fragment stage is the
// shared PBR shading (pbr_shade.wgsl) with the per-instance colour/emissive multipliers.
//
// Per vertex (p = source position in object space, all deformers in stack order):
//   p = deformLocal(p)           local-space deformers (kind < 8)
//   p = instance(p)              position + rotate(quaternion, p * scale)
//   p = object.model * p         the object/parent matrix (identity in this phase)
//   p = deformWorld(p)           world-space deformers (kind >= 16)
// The normal is cross(chain(p + eps t1) - chain(p), chain(p + eps t2) - chain(p)) for a tangent
// basis (t1, t2) of the source normal, flipped into the hemisphere of the transformed source
// normal; eps = timeInfo.z (1e-3 x source bounds radius, set by the renderer).
//
// Fields (ADR-025, fields.wgsl): the Field deformer (kind 5) samples slot params.x at the
// vertex's current world position and displaces in the deformer's space (vector fields: v *
// amount, rotated into object space for local deformers; scalar fields: along the normal or the
// axis by s * amount). fieldInfo.x/y multiply the emission by 1 + amount * fieldScalar(slot,
// worldPos) in the fragment. Point sources (fieldInfo.z) are camera-facing quads: the centre is
// the instance origin through the object matrix and the world deformers, the quad spans the
// camera right/up axes scaled by the instance scale, the normal faces the camera.
//
// Splines (ADR-026, spline.wgsl): the Path deformer (kind 6, local space only) is a curve
// deform: the object-space coordinate along the deformer axis (from its centre) maps to arc
// length d = pathOffset + coord * pathScale on spline slot params.x, and the perpendicular
// components (u along cross(up, axis), v along cross(axis, u)) are placed in the spline frame:
// p' = S(d).position + (binormal * u + normal * v) * S.scale after rotating (u, v) by pathRoll;
// result = mix(p, p', amount). The renderer resolves pathScale to units per object unit (the
// "fit" mode divides the spline length by the source extent along the axis).
//
// Culling and LOD (ADR-029, cull.wgsl): when fieldInfo.w is 1 the draw is indirect and reads its
// instance through visibleIndices[instance_index] (binding 5), the compacted list of the LOD level
// being drawn; the ProceduralUniforms slot is per level, so LOD2/LOD3 billboards set fieldInfo.z
// and take the same camera-facing Point path as Point sources. fieldInfo.w = 0 keeps the original
// path byte for byte.
//
// Bind groups: 0 frame (common.wgsl), 1 = {0 ObjectUniforms (dynamic offset; model = object
// matrix, material fields), 1 instances (read-only storage; the live buffer when the object has
// effectors), 2 ProceduralUniforms, 3 FieldBlock, 4 SplineTable, 5 visible list}, 2 material,
// 3 IBL (both declared in pbr_shade.wgsl). Mirrors rendering/procedural_renderer.hpp.
#include "common.wgsl"
// ADR-138: whether this module's draws are the procedural scatter, which is the share tier
// assignment could actually reach on Glowmere (authored entities are 77% of coverage and the
// terrain can never be demoted). `pbr_shade.wgsl` reads it to pick which tier applies. Every
// includer must define it -- a missing one is a compile error rather than a silent wrong tier.
const kProceduralDraw: bool = true;
// ADR-3377: whether the surface is marched, not made of triangles. Every includer of pbr_shade.wgsl defines it.
const kMarchedDraw: bool = false;
// ADR-155: this draw's rung tier, or 0 (Full) for a path that has no rungs. Defined by
// every includer of pbr_shade.wgsl, so a missing one is a compile error.
fn proceduralRungTier() -> f32 { return proc.prevInfo.z; }
// ADR-1152: no authored micro-geometry on this path (see SurfaceDetail in pbr_shade.wgsl).
fn surfaceDetail() -> SurfaceDetail { return SurfaceDetail(vec3<f32>(0.0), 0.0, vec3<f32>(0.0), 0.0, 0.0, 0.0, 0.0); }
#include "pbr_shade.wgsl"
#include "fields.wgsl"
#include "spline.wgsl"
// ADR-360: wind.wgsl is included by common.wgsl now, because the mesh vertex stage deforms too.
// The include directive does not de-duplicate, so it must not be included twice.
#include "chroma.wgsl"

struct InstanceRecord {
    position: vec4<f32>,  // xyz, w = density
    rotation: vec4<f32>,  // unit quaternion (x, y, z, w)
    scale: vec4<f32>,     // xyz, w = normalised index
    random: vec4<f32>,    // four hashed randoms in [0, 1)
    color: vec4<f32>,     // rgb = base colour multiplier, a = instance id
    emissive: vec4<f32>,  // rgb = emissive multiplier, a = extra lane
};

// One deformer slot (64 bytes). Kinds: 0 bend, 1 twist, 2 sine, 3 noise, 4 displacement,
// 5 field, 6 path; + 8 when the deformer acts in world space; < 0 = disabled slot.
struct DeformerUniform {
    axisKind: vec4<f32>,     // xyz = unit axis, w = kind code (see above)
    centerAmount: vec4<f32>, // xyz = center, w = amount
    params: vec4<f32>,       // x = frequency (sine) | spatial scale (noise, displacement) | field slot (field, -1 none) | spline slot (path), y = speed | alongNormal (field) | pathScale (path), z = phase | pathOffset (path), w = falloff | pathRoll (path)
    extra: vec4<f32>,        // xyz = displacement axis (sine) | bend direction (bend) | axis mask (noise); w = bitcast<u32> seed
};

struct ProceduralUniforms {
    timeInfo: vec4<f32>,  // x = render time, y = deformer count, z = normal epsilon, w = 1 when a depth-only draw runs the material program for its cutout (ADR-1590)
    fieldInfo: vec4<f32>, // x = emissive field slot (-1 none), y = emissive field amount, z = point source or LOD billboard (1/0), w = indirection enabled (1/0)
    prevInfo: vec4<f32>,  // x = last frame's render time (ADR-035 velocity: deformation motion),
                          // y = 1 when this draw has Tier 1 simulated instances (ADR-056), zw = 0
    // ADR-055 Tier 0 vegetation motion. See wind.wgsl for the meaning of the three vectors; every
    // number in them was resolved on the CPU by wind::motionResponse, so the vertex stage evaluates
    // no transfer function. windSway.w is 0 for anything that does not sway (rock, water, a scene
    // with no wind), and it is uniform across a draw.
    windSway: vec4<f32>,
    windTiming: vec4<f32>,
    windPlant: vec4<f32>,
    // ADR-057: x = hue swing in turns (0 = off), y = 1/metres, z = radians per second, w = 0.
    chroma: vec4<f32>,
    // Step 1 of the chain: the source mesh's own placement, applied to the vertex before any
    // deformer runs. Mirrors ProceduralGeometry::instanceMatrix()'s trailing sourceTransform.
    sourceMatrix: mat4x4<f32>,
    sourceNormalMatrix: mat4x4<f32>,
    deformers: array<DeformerUniform, 8>,
    // ADR-1073: the wire lines, read only by vs_proc_wire / fs_proc_wire. rgb = colour x intensity,
    // w = opacity. The line's width (pixels at 1080 lines) rides in prevInfo.w. Fills the 768-byte slot.
    wire: vec4<f32>,
};

@group(1) @binding(1) var<storage, read> instances: array<InstanceRecord>;
@group(1) @binding(2) var<uniform> proc: ProceduralUniforms;
@group(1) @binding(3) var<uniform> fieldBlock: FieldBlock;
@group(1) @binding(4) var<storage, read> splineTable: SplineTable;
// Culling / LOD (ADR-029, cull.wgsl): the compacted visible list of this draw's LOD level, bound
// at the level's slice of the object's visible buffer. Read-only storage is allowed in a vertex
// stage. When fieldInfo.w is 0 the object is not culled, this binding is an inert placeholder and
// instance_index addresses `instances` directly - exactly the pre-culling path.
@group(1) @binding(5) var<storage, read> visibleIndices: array<u32>;
// ADR-056 Tier 1. `plantSlots[recordIndex]` is 0 for a plant the Tier 0 transfer function draws and
// slot+1 for one an integrator is simulating on the CPU; `plantBend[slot]` is that plant's tip
// offset in units of its height, this frame in xy and last frame in zw. Both are inert placeholders
// for a draw with prevInfo.y == 0, which is every draw that existed before this. The slot map is a
// per-record array but is only ever *written* where the active set changed; the bend array is
// compact, so what crosses the bus each frame is proportional to the number of plants being
// simulated and not to the size of the layer.
@group(1) @binding(6) var<storage, read> plantSlots: array<u32>;
@group(1) @binding(7) var<storage, read> plantBend: array<vec4<f32>>;
// ADR-703 (FXL): the per-owner effect records -- the same records the entity path reads, in a copy
// this renderer owns (procedural_renderer.cpp). Every instance of an object takes its owner's record
// through the object slot's `fxA`, which is how a Glow on Glowmere's `visitor` saucer reaches it.
@group(1) @binding(8) var<storage, read> entityFx: array<EntityFx>;

const DEFORM_BEND: i32 = 0;
const DEFORM_TWIST: i32 = 1;
const DEFORM_SINE: i32 = 2;
const DEFORM_NOISE: i32 = 3;
const DEFORM_DISPLACEMENT: i32 = 4;
const DEFORM_FIELD: i32 = 5;
const DEFORM_PATH: i32 = 6;
const DEFORM_STREAMLINE: i32 = 7; // ADR-1181: only the fiber path reads it; the chain passes it through
const DEFORM_HINGE: i32 = 8;      // ADR-1672
const DEFORM_BLOCKS: i32 = 9;     // ADR-1674
const DEFORM_WORLD: i32 = 16;     // ADR-1672: the world flag (it was 8)

// ---- transforms ------------------------------------------------------------------------------

fn quatRotate(q: vec4<f32>, v: vec3<f32>) -> vec3<f32> {
    let t = 2.0 * cross(q.xyz, v);
    return v + q.w * t + cross(q.xyz, t);
}

// Rodrigues rotation of p about the axis through c. angle 0 returns p exactly.
fn rotateAbout(p: vec3<f32>, c: vec3<f32>, axis: vec3<f32>, angle: f32) -> vec3<f32> {
    let q = p - c;
    let s = sin(angle);
    let co = cos(angle);
    return c + q * co + cross(axis, q) * s + axis * (dot(axis, q) * (1.0 - co));
}

// Any unit vector perpendicular to the unit vector a.
fn perpendicularTo(a: vec3<f32>) -> vec3<f32> {
    var helper = vec3<f32>(0.0, 1.0, 0.0);
    if (abs(a.y) > 0.9) {
        helper = vec3<f32>(1.0, 0.0, 0.0);
    }
    return normalize(cross(helper, a));
}

// The instance transform of an object-space point.
fn instancePoint(inst: InstanceRecord, p: vec3<f32>) -> vec3<f32> {
    return inst.position.xyz + quatRotate(inst.rotation, p * inst.scale.xyz);
}

// ---- deformers -------------------------------------------------------------------------------
// Semantics (scene/procedural.hpp): axis is unit, c = center in the deformer's space, a = amount,
// t = render time. falloff > 0 ramps the effect 0..1 with |dot(p - c, axis)| / falloff for
// twist, sine, noise and displacement; for bend it clamps the bent extent to +-falloff.

// Classic Barr bend: the coordinate y along `axis` maps to an arc of radius R = 1/k (k = amount,
// radians per unit) that bends towards `dir` (extra.xyz projected perpendicular to axis, +X by
// default): x' = R - (R - x) cos(theta), y' = (R - x) sin(theta), theta = k * y; the component
// along cross(axis, dir) is unchanged. Beyond +-falloff (when falloff > 0) the remainder of y
// continues rigidly along the end tangent. |k| < 1e-6 is the identity. The arc terms are
// evaluated as x cos(theta) + 2 sin^2(theta/2) / k and sin(theta) / k - x sin(theta), which are
// the same expressions without the catastrophic cancellation of R - R cos(theta) for small k.
fn bendPoint(p: vec3<f32>, c: vec3<f32>, axis: vec3<f32>, k: f32, dirIn: vec3<f32>, falloff: f32) -> vec3<f32> {
    if (abs(k) < 1e-6) {
        return p;
    }
    var dir = dirIn - axis * dot(dirIn, axis);
    if (dot(dir, dir) < 1e-12) {
        dir = perpendicularTo(axis);
    } else {
        dir = normalize(dir);
    }
    let b = cross(axis, dir);
    let rel = p - c;
    let x = dot(rel, dir);
    let y = dot(rel, axis);
    let z = dot(rel, b);
    var yb = y;
    if (falloff > 0.0) {
        yb = clamp(y, -falloff, falloff);
    }
    let theta = k * yb;
    let st = sin(theta);
    let ct = cos(theta);
    let sh = sin(theta * 0.5);
    let rest = y - yb;
    let xp = x * ct + 2.0 * sh * sh / k + rest * st;
    let yp = st / k - x * st + rest * ct;
    return c + dir * xp + axis * yp + b * z;
}

// ADR-1672: a soft-masked rigid turn (scene/procedural.hpp, Hinge): a jaw that opens a mouth, a lid. The CPU twin is
// procedural.cpp applyHinge -- same arithmetic, same order.
fn hingePoint(p: vec3<f32>, c: vec3<f32>, axisIn: vec3<f32>, amount: f32, fwdIn: vec3<f32>, params: vec4<f32>,
              upOffset: f32) -> vec3<f32> {
    if (amount == 0.0) {
        return p;
    }
    let a = axisIn;
    // ADR-1672: the purse travels as the forward vector's length past 1 (procedural_renderer packs it)
    let purse = max(length(fwdIn) - 1.0, 0.0);
    var fwd = fwdIn - a * dot(fwdIn, a);
    if (dot(fwd, fwd) < 1e-12) {
        fwd = perpendicularTo(a);
    } else {
        fwd = normalize(fwd);
    }
    let up = normalize(cross(fwd, a));
    let r = max(params.w, 1e-6);
    let cw = max(params.x, 1e-6);
    let dy = dot(p - c, up) - params.z;
    let e = 0.004 * r;
    let slit = 1.0 - smoothstep(-e, e, dy);
    let m = c + fwd * params.y + up * upOffset;
    let lat = abs(dot(p - m, a));
    let u = min(lat / cw, 1.0);
    var taper = 1.0 - u * u;
    if (purse > 1e-4) {
        taper = taper + min(purse, 1.0) * (sqrt(1.0 - u * u) - taper);
    }
    let lip = taper + (1.0 - taper) * smoothstep(0.0, 0.25 * r, -dy);
    let mask = 1.0 - smoothstep(0.25, 1.0, length(p - m) / r); // as procedural.cpp HINGE_EASE
    let angle = amount * slit * lip * mask;
    var out = p;
    if (angle != 0.0) {
        out = rotateAbout(p, c, a, angle);
    }
    if (purse > 1e-4) {
        let t = amount * purse;
        let L = 0.25 * r;
        let sa = dot(p - m, a);
        let near = 1.0 - smoothstep(0.0, L, abs(dy));
        let latw = 1.0 - smoothstep(cw, 2.0 * cw, lat);
        let inward = -sign(sa) * min(lat, cw) * 0.5 * t * near * latw;
        var raise = 0.0;
        if (dy > 0.0) {
            raise = 0.20 * t * r * taper * (1.0 - smoothstep(0.0, L, dy));
        }
        let push = 0.10 * t * r * near * (1.0 - smoothstep(0.0, 2.0 * cw, lat));
        out = out + a * inward + up * raise + fwd * push;
    }
    return out;
}

// ADR-1674: block corruption (scene/procedural.hpp, Blocks). The CPU twin is procedural.cpp applyBlocks -- the same
// integer hash, bit for bit. params = (frequency, scale, phase, falloff); extra.xyz = the displacement axis.
fn blockHash(c: vec3<i32>, seed: u32) -> u32 {
    var h = (bitcast<u32>(c.x) * 73856093u) ^ (bitcast<u32>(c.y) * 19349663u) ^ (bitcast<u32>(c.z) * 83492791u) ^
            (seed * 2654435761u);
    h = h ^ (h >> 16u);
    h = h * 0x7feb352du;
    h = h ^ (h >> 15u);
    h = h * 0x846ca68bu;
    h = h ^ (h >> 16u);
    return h;
}

fn blocksPoint(p: vec3<f32>, c: vec3<f32>, axis: vec3<f32>, amount: f32, params: vec4<f32>, dir: vec3<f32>,
               ramp: f32) -> vec3<f32> {
    if (amount == 0.0 || !(params.w > 0.0)) {
        return p;
    }
    let f = max(params.x, 1e-4);
    let w = f / max(params.y, 1e-4);
    let cell = vec3<i32>(i32(floor(p.x * w)), i32(floor(p.y * f)), i32(floor(p.z * w)));
    let base = bitcast<u32>(i32(floor(params.z))) * 977u;   // the epoch, the seed folded in by the packer
    let pick = f32(blockHash(cell, base) & 0xFFFFFFu) / 16777216.0;
    if (pick >= params.w) {
        return p;
    }
    let h = f32(blockHash(cell, base + 7919u) & 0xFFFFFFu) / 16777216.0;
    var weight = 1.0;
    if (ramp > 0.0) {
        weight = clamp(abs(dot(p - c, axis)) / ramp, 0.0, 1.0);
    }
    return p + dir * (amount * weight * (h * 2.0 - 1.0));
}

fn falloffRamp(y: f32, falloff: f32) -> f32 {
    if (falloff > 0.0) {
        return clamp(abs(y) / falloff, 0.0, 1.0);
    }
    return 1.0;
}

// Applies one deformer (kind without the world flag) to p; n is the source normal expressed in
// the deformer's space (used by displacement only). Field deformers are handled by the chain.
fn applyDeformer(d: DeformerUniform, kind: i32, p: vec3<f32>, n: vec3<f32>, t: f32) -> vec3<f32> {
    let axis = d.axisKind.xyz;
    let c = d.centerAmount.xyz;
    let amount = d.centerAmount.w;
    let falloff = d.params.w;
    let speed = d.params.y;
    let phase = d.params.z;
    let y = dot(p - c, axis);
    if (kind == DEFORM_BEND) {
        return bendPoint(p, c, axis, amount, d.extra.xyz, falloff);
    }
    if (kind == DEFORM_HINGE) {
        return hingePoint(p, c, axis, amount, d.extra.xyz, d.params, d.extra.w);
    }
    let ramp = falloffRamp(y, falloff);
    if (kind == DEFORM_TWIST) {
        // rotation about axis by amount * distance along the axis (+ speed * t + phase)
        let angle = amount * y * ramp + speed * t + phase;
        return rotateAbout(p, c, axis, angle);
    }
    if (kind == DEFORM_SINE) {
        let arg = y * d.params.x + phase + speed * t;
        return p + d.extra.xyz * (amount * ramp * sin(arg));
    }
    let seed = bitcast<u32>(d.extra.w);
    if (kind == DEFORM_BLOCKS) {
        // ADR-1674: extra.w is the still band's ramp distance (speed), not seed bits
        return blocksPoint(p, c, axis, amount, d.params, d.extra.xyz, d.extra.w);
    }
    let q = p * d.params.x + vec3<f32>(t * speed);
    if (kind == DEFORM_NOISE) {
        // three decorrelated channels: the input offset per axis; the seed selects the hash lattice
        let nz = vec3<f32>(fbm3(q, seed), fbm3(q + vec3<f32>(31.7), seed), fbm3(q + vec3<f32>(67.3), seed)) * 2.0 -
                 vec3<f32>(1.0);
        return p + nz * d.extra.xyz * (amount * ramp);
    }
    if (kind == DEFORM_DISPLACEMENT) {
        return p + n * (amount * ramp * (fbm3(q, seed) * 2.0 - 1.0));
    }
    return p;
}

// Field deformers. ADR-1561: the field evaluator (fields.wgsl, every kind) is the largest thing in this file, and the
// Metal compiler inlines a whole copy of it at every call site. Called from each deformer branch of each of the four
// chain evaluations a lit vertex makes, it was compiled about twenty times over, and the procedural pipelines took
// 126 s (lit) and 88 s (depth) to compile cold on an M2 Max. So a field deformer is two steps: `fieldDeformerSample`
// is the one place the evaluator is called (one scalar and one vector call), and the two `apply...FieldDeformer`
// functions only do the arithmetic around it. The arithmetic is what it was.
struct FieldDeformerSample {
    vector: vec3<f32>,
    scalar: f32,
    isVector: bool,
};

fn fieldDeformerSample(slot: i32, at: vec3<f32>) -> FieldDeformerSample {
    var out: FieldDeformerSample;
    out.vector = vec3<f32>(0.0);
    out.scalar = 0.0;
    out.isVector = fieldTypeOf(slot) == FIELD_TYPE_VECTOR;
    if (out.isVector) {
        out.vector = fieldVector(slot, at);
    } else {
        out.scalar = fieldScalar(slot, at);
    }
    return out;
}

// Field deformer on a world-space point: samples slot params.x at p and displaces p (vector
// fields by v * amount; scalar fields along the world normal or the axis by s * amount).
fn applyWorldFieldDeformer(d: DeformerUniform, p: vec3<f32>, nWorld: vec3<f32>, f: FieldDeformerSample) -> vec3<f32> {
    let amount = d.centerAmount.w;
    if (f.isVector) {
        return p + f.vector * amount;
    }
    var dir = d.axisKind.xyz;
    if (d.params.y > 0.5) {
        dir = nWorld;
    }
    return p + dir * (f.scalar * amount);
}

// The point a local field deformer samples at: p's current world position.
fn localFieldDeformerPoint(p: vec3<f32>, inst: InstanceRecord) -> vec3<f32> {
    return (object.model * vec4<f32>(instancePoint(inst, p), 1.0)).xyz;
}

// Field deformer on an object-space point: samples at the point's current world position and
// brings vector results back through the inverse of the object's linear part (the transpose of
// its normal matrix) and the instance rotation and scale.
fn applyLocalFieldDeformer(d: DeformerUniform, p: vec3<f32>, nLocal: vec3<f32>, inst: InstanceRecord,
                           f: FieldDeformerSample) -> vec3<f32> {
    let amount = d.centerAmount.w;
    if (f.isVector) {
        let s = inst.scale.xyz;
        let safeScale = select(s, vec3<f32>(1.0), abs(s) < vec3<f32>(1e-8));
        let nm = object.normalMatrix;
        let objInv = transpose(mat3x3<f32>(nm[0].xyz, nm[1].xyz, nm[2].xyz));
        let conj = vec4<f32>(-inst.rotation.xyz, inst.rotation.w);
        let vObj = objInv * f.vector;
        return p + (quatRotate(conj, vObj) / safeScale) * amount;
    }
    var dir = d.axisKind.xyz;
    if (d.params.y > 0.5) {
        dir = nLocal;
    }
    return p + dir * (f.scalar * amount);
}

// Path deformer (object space): see the header comment. Mirrors scene::applyPathDeformer.
fn applyPathDeformer(d: DeformerUniform, p: vec3<f32>) -> vec3<f32> {
    let slot = i32(floor(d.params.x + 0.5));
    if (slot < 0) {
        return p;
    }
    let axis = d.axisKind.xyz;
    var up = vec3<f32>(0.0, 1.0, 0.0);
    if (abs(axis.y) > 0.999) {
        up = vec3<f32>(1.0, 0.0, 0.0);
    }
    let u = normalize(cross(up, axis));
    let v = cross(axis, u);
    let q = p - d.centerAmount.xyz;
    let coord = dot(q, axis);
    let cu = dot(q, u);
    let cv = dot(q, v);
    let s = splineSample(slot, d.params.z + coord * d.params.y);
    let cr = cos(d.params.w);
    let sr = sin(d.params.w);
    let ru = cu * cr - cv * sr;
    let rv = cu * sr + cv * cr;
    let bent = s.position + (s.binormal * ru + s.normal * rv) * s.scale;
    return mix(p, bent, d.centerAmount.w);
}

fn deformerCode(d: DeformerUniform) -> i32 {
    return i32(floor(d.axisKind.w + 0.5)); // -1 stays -1 (disabled)
}

// The chain for one point (ADR-1561: one loop over both halves, so each deformer kind -- above all the field
// evaluator -- is compiled once per call rather than once per half). `fromWorld` false: the whole chain -- the local
// deformers in order, then the instance and the object (`model`), then the world deformers in order. `fromWorld`
// true: the world deformers alone, on a point already in world space (`model` and `nLocal` unread). The arithmetic,
// and its order, is what the two separate loops did.
//
// ADR-2237: PROC_DEFORMERS false is the plain-mesh variant, for a draw with no enabled deformer (chosen per draw on the
// CPU). Its chain is what the loop computes when every slot is disabled -- the instance, then the object, the same
// expressions in the same order -- without the loop and every deformer kind compiled into the vertex program.
override PROC_DEFORMERS: bool = true;

fn deformRun(pIn: vec3<f32>, nLocal: vec3<f32>, nWorld: vec3<f32>, inst: InstanceRecord, t: f32,
             model: mat4x4<f32>, fromWorld: bool) -> vec3<f32> {
    if (!PROC_DEFORMERS) {
        if (fromWorld) {
            return pIn;
        }
        return (model * vec4<f32>(instancePoint(inst, pIn), 1.0)).xyz;
    }
    let count = u32(proc.timeInfo.y + 0.5);
    var p = pIn;
    var world = fromWorld;
    var i = 0u;
    loop {
        if (i >= min(count, 8u)) {
            if (world) {
                break;
            }
            p = instancePoint(inst, p);
            p = (model * vec4<f32>(p, 1.0)).xyz;
            world = true;
            i = 0u;
            continue;
        }
        let d = proc.deformers[i];
        let code = deformerCode(d);
        i = i + 1u;
        var kind = code;
        if (world) {
            if (code < DEFORM_WORLD) { continue; }
            kind = code - DEFORM_WORLD;
        } else if (code < 0 || code >= DEFORM_WORLD) {
            continue;
        }
        if (kind == DEFORM_FIELD) {
            let slot = i32(floor(d.params.x + 0.5));
            if (slot < 0) { continue; }
            let f = fieldDeformerSample(slot, select(localFieldDeformerPoint(p, inst), p, world));
            if (world) {
                p = applyWorldFieldDeformer(d, p, nWorld, f);
            } else {
                p = applyLocalFieldDeformer(d, p, nLocal, inst, f);
            }
        } else if (kind == DEFORM_PATH && !world) {
            p = applyPathDeformer(d, p);
        } else {
            p = applyDeformer(d, kind, p, select(nLocal, nWorld, world), t);
        }
    }
    return p;
}

// The whole chain for one source point: local deformers, instance, object, world deformers.
fn deformChain(pIn: vec3<f32>, nLocal: vec3<f32>, nWorld: vec3<f32>, inst: InstanceRecord, t: f32,
               model: mat4x4<f32>) -> vec3<f32> {
    return deformRun(pIn, nLocal, nWorld, inst, t, model, false);
}

// ---- ADR-1180/1181: fibers ---------------------------------------------------------------------
// A Fiber source is a strip whose vertex pair k sits at arc length in.position.y; the normal lane
// carries (segment length ds, min pixels at 1080 lines, root half-width). The centre line is
// r_0 = the instance root, d_0 = the instance rotation of +Y, and per segment
//   d_{k+1} = normalize(d_k + v(r_k) * amount * ramp(k ds) * ds),  r_{k+1} = r_k + d_{k+1} * ds
// summed over every Streamline deformer of the stack (none: straight). Vertex k integrates k steps and
// one more for its tangent, so every vertex of a fiber agrees on the shared points exactly, with no
// buffer between the passes. Mirrors scene::fiberCentreLine.

// Whether this draw has any Streamline deformer (uniform per draw).
fn fiberHasStreamline() -> bool {
    let count = u32(proc.timeInfo.y + 0.5);
    for (var i = 0u; i < 8u; i = i + 1u) {
        if (i >= count) { break; }
        let code = deformerCode(proc.deformers[i]);
        if (code == DEFORM_STREAMLINE || code == DEFORM_STREAMLINE + DEFORM_WORLD) {
            return true;
        }
    }
    return false;
}

// The summed pull of every Streamline deformer of the stack at r for arc length a (each with its own field,
// steering, stiffness ramp and tension -- extra.x). The fallback twin of fiber_strands.wgsl `strandPull`.
fn fiberPull(r: vec3<f32>, arc: f32) -> vec3<f32> {
    let count = u32(proc.timeInfo.y + 0.5);
    var pull = vec3<f32>(0.0);
    for (var i = 0u; i < 8u; i = i + 1u) {
        if (i >= count) { break; }
        let def = proc.deformers[i];
        let code = deformerCode(def);
        if (code != DEFORM_STREAMLINE && code != DEFORM_STREAMLINE + DEFORM_WORLD) { continue; }
        let slot = i32(floor(def.params.x + 0.5));
        var ramp = 1.0;
        if (def.params.w > 0.0) {
            ramp = clamp(arc / def.params.w, 0.0, 1.0);
        }
        var v = fieldVector(slot, r) * (def.centerAmount.w * ramp);
        if (def.extra.x > 0.0) {
            let m = length(v);
            v = select(vec3<f32>(0.0), v * (max(m - def.extra.x, 0.0) / m), m > 1e-8);
        }
        pull = pull + v;
    }
    return pull;
}

fn fiberTurnBy(d: vec3<f32>, pull: vec3<f32>, h: f32) -> vec3<f32> {
    let turned = d + pull * h;
    let len = length(turned);
    if (len > 1e-6) {
        return turned / len;
    }
    return d;
}

// One midpoint (RK2) step's new direction from (d, r) at arc length `arc`: two pulls, at r and at the midpoint. The
// pulls go through one call of fiberPull (ADR-1561: its field evaluator is compiled once per call site).
fn fiberTurn(d: vec3<f32>, r: vec3<f32>, arc: f32, ds: f32) -> vec3<f32> {
    var half = d;
    var turned = d;
    for (var j = 0u; j < 2u; j = j + 1u) {
        let second = j == 1u;
        let at = select(r, r + half * (0.5 * ds), second);
        let pull = fiberPull(at, select(arc, arc + 0.5 * ds, second));
        if (second) {
            turned = fiberTurnBy(d, pull, ds);
        } else {
            half = fiberTurnBy(d, pull, 0.5 * ds);
        }
    }
    return turned;
}

struct FiberPoint {
    centre: vec3<f32>,
    tangent: vec3<f32>,
};

fn fiberPoint(root: vec3<f32>, axis: vec3<f32>, k: u32, ds: f32) -> FiberPoint {
    var r = root;
    var d = axis;
    var out: FiberPoint;
    if (!fiberHasStreamline()) {
        out.centre = r + d * (ds * f32(k));
        out.tangent = d;
        return out;
    }
    // k steps (at most 64), then one more turn for the tangent, all through one call of fiberTurn (ADR-1561).
    let steps = min(k, 64u);
    for (var i = 0u; i <= steps; i = i + 1u) {
        let last = i == steps;
        let turned = fiberTurn(d, r, ds * f32(select(i, k, last)), ds);
        if (last) {
            out.tangent = turned;
        } else {
            d = turned;
            r = r + d * ds;
        }
    }
    out.centre = r;
    return out;
}

// Screen pixels per metre across the fiber at c (0 behind the camera).
fn pixelsPerMetreAt(c: vec3<f32>, across: vec3<f32>, half: f32) -> f32 {
    let probe = max(half, 1e-4);
    let c0 = frame.viewProj * vec4<f32>(c, 1.0);
    let c1 = frame.viewProj * vec4<f32>(c + across * probe, 1.0);
    if (c0.w <= 1e-4 || c1.w <= 1e-4) {
        return 0.0;
    }
    return length((c1.xy / c1.w - c0.xy / c0.w) * 0.5 * frame.targetSize.xy) / probe;
}

// ADR-1181: the strand pass's centre line, when it is bound: the first Streamline deformer carries
// (params.y = segments per fiber in the buffer, params.z = 1 when bound). Binding 7 holds the strands
// for a fiber draw (it is ADR-056's bend array on a simulated plant layer, which a fiber never is).
// Returns w = 0 when unbound, and the vertex stage integrates the line itself.
fn fiberStrandInfo() -> vec2<f32> {
    let count = u32(proc.timeInfo.y + 0.5);
    for (var i = 0u; i < 8u; i = i + 1u) {
        if (i >= count) { break; }
        let def = proc.deformers[i];
        let code = deformerCode(def);
        if (code == DEFORM_STREAMLINE || code == DEFORM_STREAMLINE + DEFORM_WORLD) {
            return vec2<f32>(def.params.y, def.params.z);
        }
    }
    return vec2<f32>(0.0);
}

fn fiberStrandPoint(recordIndex: u32, segments: u32, k: u32) -> FiberPoint {
    let base = recordIndex * (segments + 1u);
    let kk = min(k, segments);
    let p = plantBend[base + kk].xyz;
    let a = plantBend[base + select(kk - 1u, 0u, kk == 0u)].xyz;
    let b = plantBend[base + min(kk + 1u, segments)].xyz;
    var out: FiberPoint;
    out.centre = p;
    let dt = b - a;
    out.tangent = select(vec3<f32>(0.0, 1.0, 0.0), normalize(dt), dot(dt, dt) > 1e-14);
    return out;
}

// The fiber's centre-line point and tangent for this vertex, before the world deformers (procVertex applies them, in
// its one chain loop: ADR-1561).
fn fiberCentreLine(in: VertexIn, inst: InstanceRecord, recordIndex: u32) -> FiberPoint {
    let ds = in.normal.x * inst.scale.y;
    let k = u32(floor(in.position.y / max(in.normal.x, 1e-9) + 0.5));
    let root = (object.model * vec4<f32>(inst.position.xyz, 1.0)).xyz;
    let axis = normalize((object.model * vec4<f32>(quatRotate(inst.rotation, vec3<f32>(0.0, 1.0, 0.0)), 0.0)).xyz);
    let strand = fiberStrandInfo();
    var fp: FiberPoint;
    if (strand.y > 0.5) {
        let segments = u32(strand.x + 0.5);
        // This mesh may be a coarser LOD level: its vertex at arc fraction uv.y is the buffer's nearest point.
        fp = fiberStrandPoint(recordIndex, segments, u32(floor(in.uv.y * f32(segments) + 0.5)));
    } else {
        fp = fiberPoint(root, axis, k, ds);
    }
    return fp;
}

// The fiber vertex around its centre point `c` (fp's centre through the world deformers).
fn fiberVertex(in: VertexIn, inst: InstanceRecord, outIn: ProcVertexOut, fp: FiberPoint, c: vec3<f32>) -> ProcVertexOut {
    var out = outIn;
    let widthScale = inst.scale.x;
    let k = u32(floor(in.position.y / max(in.normal.x, 1e-9) + 0.5));
    let side = select(-1.0, 1.0, in.position.x > 0.0);
    var half = abs(in.position.x) * widthScale;
    let t = fp.tangent;
    let toCamera = frame.cameraPos.xyz - c;
    let dist = max(length(toCamera), 1e-6);
    let view = toCamera / dist;
    var across = cross(t, view);
    let acrossLength = length(across);
    if (acrossLength < 1e-5) {
        across = frame.cameraRight.xyz;
    } else {
        across = across / acrossLength;
    }
    // The floor on the on-screen width, held at the cost of coverage (darkening: the fiber field is
    // drawn on black, so a fiber that covers a third of its pixel gives a third of its light).
    var coverage = 1.0;
    let minPixels = in.normal.y * frame.targetSize.y / 1080.0;
    let pixelsPerMetre = pixelsPerMetreAt(c, across, half);
    let trueHalf = half;
    if (minPixels > 0.0 && pixelsPerMetre > 0.0) {
        let halfPixels = half * pixelsPerMetre;
        let minHalf = 0.5 * minPixels;
        if (halfPixels < minHalf) {
            coverage = halfPixels / minHalf;
            half = minHalf / pixelsPerMetre;
        }
    }
    let p = c + across * (half * side);
    // A round thread: the normal turns across the strip from the side to the viewer (the two edges at
    // +-70 degrees, so the interpolated middle faces the camera and the rims catch grazing light --
    // nearly the whole half-cylinder, so a highlight exists for almost any light, as on real wire).
    let facing = normalize(view - t * dot(view, t) + vec3<f32>(0.0, 0.0, 1e-7));
    var normal = normalize(facing * 0.342 + across * (0.94 * side));
    // A thread narrower than a few pixels cannot show its own cross-section, and sampling one point of
    // it per pixel turns its highlight into glitter. There it is shaded as the whole thread would be
    // (Kajiya-Kay): with the normal of the cylinder that best reflects the key light (light 0) to the
    // viewer -- the half vector with its component along the tangent removed -- so a highlight runs
    // continuously along every fiber whose tangent is near perpendicular to it, and bundles of
    // aligned fibers light up together as one band.
    let pixelsAcross = 2.0 * trueHalf * pixelsPerMetre;
    let thin = clamp(1.0 - pixelsAcross / 4.0, 0.0, 1.0);
    if (thin > 0.0 && frame.lightCounts.y > 0.5) {
        let toLight = -frame.lights[0].directionRange.xyz;
        let h = normalize(toLight + view);
        let hPerp = h - t * dot(h, t);
        if (dot(hPerp, hPerp) > 1e-8) {
            normal = normalize(mix(normal, normalize(hPerp), thin));
        }
    }
    out.normal = normal;
    out.clip = frame.viewProj * vec4<f32>(p, 1.0);
    out.worldPos = p;
    out.prevClip = frame.prevViewProj * vec4<f32>(p, 1.0);
    out.instColor = vec4<f32>(out.instColor.rgb * coverage, out.instColor.a);
    out.instEmissive = vec4<f32>(out.instEmissive.rgb * coverage, out.instEmissive.w);
    out.localPos = vec3<f32>(side, f32(k) * in.normal.x, 0.0);
    return out;
}

// ---- vertex / fragment -------------------------------------------------------------------------

struct ProcVertexOut {
    @invariant @builtin(position) clip: vec4<f32>,
    @location(0) worldPos: vec3<f32>,
    @location(1) normal: vec3<f32>,
    @location(2) uv: vec2<f32>,
    @location(3) instColor: vec4<f32>,    // rgb = base colour multiplier, a = instance id
    @location(4) instEmissive: vec4<f32>, // rgb = emissive multiplier, a = extra lane
    // ADR-030 material inputs: the source position before the deformer stack and the instance record.
    @location(5) localPos: vec3<f32>,
    @location(6) instRandom: vec4<f32>,
    @location(7) instIndex: f32,          // normalised instance index in [0, 1]
    @location(8) prevClip: vec4<f32>,     // last frame's clip position, for the velocity target
    // ADR-904: the instance's emission variation as (hue turns, gain), constant across an instance.
    @location(9) @interpolate(flat) variation: vec2<f32>,
    // ADR-1995: a tile record's contour side dimming (position.w; flat, so the packed integer arrives exact).
    @location(10) @interpolate(flat) instSides: f32,
    // ADR-2008: a tile slab's world centre (xyz) and its half width (w); w = 0 for anything that is not a tiles slab.
    @location(11) @interpolate(flat) tileCentre: vec4<f32>,
};

// ADR-1491: one vertex stage, two entries. `vs_proc` (the lit pass) and `vs_proc_depth` (the depth prepass and the
// shadow passes) run the same code with `depthOnly` a constant, so the compiler drops what a depth-only draw never
// reads: the two extra chain evaluations of the finite-difference normal (unless a masked material's cutout program
// reads the normal in `fs_proc_depth`) and the previous-frame chain of the velocity. The position is the same
// expression in both, and `clip` is @invariant, so the lit pass's LessEqual test against the prepass still holds.
@vertex
fn vs_proc(in: VertexIn, @builtin(instance_index) instanceIndex: u32) -> ProcVertexOut {
    return procVertex(in, instanceIndex, false);
}

@vertex
fn vs_proc_depth(in: VertexIn, @builtin(instance_index) instanceIndex: u32) -> ProcVertexOut {
    return procVertex(in, instanceIndex, true);
}

fn procVertex(in: VertexIn, instanceIndex: u32, depthOnly: bool) -> ProcVertexOut {
    // Indirection is per draw (uniform across the whole draw), so both paths stay coherent.
    var recordIndex = instanceIndex;
    if (proc.fieldInfo.w > 0.5) { recordIndex = visibleIndices[instanceIndex]; }
    let inst = instances[recordIndex];
    fieldElement = inst.random.w; // ADR-1116: Field deformers sample per element, as the effector pass does
    var out: ProcVertexOut;
    out.tileCentre = vec4<f32>(0.0);
    out.uv = in.uv;
    out.instColor = inst.color;
    // ADR-057: the hue drifts where this specimen stands, sampled once per vertex at the root so
    // it is constant across the instance and interpolates exactly.
    var instEmissive = inst.emissive;
    // ADR-904: for a program that writes emission and leaves the variation to the engine
    // (proc.chroma.w, uniform per draw), the multiplier read back as the rotation and gain it was
    // made from. Everything else keeps (0, 1) and pays nothing.
    var variation = vec2<f32>(0.0, 1.0);
    if (proc.chroma.w > 0.5) {
        variation = emissionVariationOf(object.emissive.rgb, inst.emissive.rgb);
    }
    if (proc.chroma.x > 0.0) {
        let chromaRoot = (object.model * vec4<f32>(inst.position.xyz, 1.0)).xyz;
        let turns = livingChromaTurns(chromaRoot, proc.timeInfo.x, proc.chroma.x, proc.chroma.y,
                                      proc.chroma.z);
        instEmissive = vec4<f32>(
            livingChromaMultiplier(object.emissive.rgb, instEmissive.rgb, turns), instEmissive.w);
        variation.x = variation.x + turns;
    }
    out.instEmissive = instEmissive;
    out.variation = variation;
    out.localPos = in.position;
    out.instRandom = inst.random;
    out.instIndex = inst.scale.w;
    out.instSides = inst.position.w; // ADR-1995

    // ADR-1180 fibers, points and meshes share one evaluation of the deformer chain (ADR-1561: deformRun, and the
    // field evaluator inside it, is compiled once per pipeline). Each path sets up its points, the one loop below
    // runs the chain on them, and each path finishes with the results.
    let isFiber = proc.fieldInfo.z > 1.5;
    let isPoint = !isFiber && proc.fieldInfo.z > 0.5;
    var fp: FiberPoint;
    if (isFiber) {
        fp = fiberCentreLine(in, inst, recordIndex);
    }
    // Point source: a camera-facing quad around the instance centre. The centre goes through
    // the object matrix and the world deformers; the quad offsets skip the deformer stack.
    let srcOffset = (proc.sourceMatrix * vec4<f32>(0.0, 0.0, 0.0, 1.0)).xyz;
    let cRest = (object.model * vec4<f32>(instancePoint(inst, srcOffset), 1.0)).xyz;
    let toCamera = normalize(frame.cameraPos.xyz - cRest + vec3<f32>(0.0, 0.0, 1e-6));
    let cPrevRest = (object.prevModel * vec4<f32>(instancePoint(inst, srcOffset), 1.0)).xyz;

    // The source transform is step 1 of the chain: the vertex and its normal enter the deformer
    // stack already placed.
    let srcPos = (proc.sourceMatrix * vec4<f32>(in.position, 1.0)).xyz;
    let srcNormal = (proc.sourceNormalMatrix * vec4<f32>(in.normal, 0.0)).xyz;
    let n = normalize(select(srcNormal, in.normal, dot(srcNormal, srcNormal) < 1e-20));
    // Tangent basis around the source normal: cross(t1, t2) == n.
    let t1 = perpendicularTo(n);
    let t2 = cross(n, t1);
    // The source normal carried through instance scale/rotation and the object's normal matrix:
    // the reference hemisphere for the finite-difference normal and the direction world-space
    // displacement pushes along.
    let s = inst.scale.xyz;
    let safeScale = select(s, vec3<f32>(1.0), abs(s) < vec3<f32>(1e-8));
    let nInst = quatRotate(inst.rotation, n / safeScale);
    let nRef = normalize((object.normalMatrix * vec4<f32>(nInst, 0.0)).xyz);
    // ADR-1021: the chain's handedness, for the normal's sign below. Only a mirror turns a surface
    // over: the object matrix, the instance scale, or a path deformer run backwards along its
    // spline. Computed here, before the chain, and not beside its use: reading `proc` after the
    // three deformChain calls (this loop, or even one prevInfo field) measured 2 ms more GPU a frame
    // in the Sonic Garden at 1080p (shadow 0.85 -> 2.4 ms) with identical images; here it is free.
    let objectLinear = mat3x3<f32>(object.model[0].xyz, object.model[1].xyz, object.model[2].xyz);
    var handedness = determinant(objectLinear) * s.x * s.y * s.z;
    let deformerCount = u32(proc.timeInfo.y + 0.5);
    var deforms = false; // ADR-1591: an enabled slot (a disabled one is packed with code -1 and moves nothing)
    for (var i = 0u; i < 8u; i = i + 1u) {
        if (i >= deformerCount) { break; }
        let d = proc.deformers[i];
        deforms = deforms || deformerCode(d) >= 0;
        if (deformerCode(d) == DEFORM_PATH && d.params.x >= 0.0 && d.params.y < 0.0 && d.centerAmount.w > 0.5) {
            handedness = -handedness;
        }
    }

    let eps = proc.timeInfo.z;
    let now = proc.timeInfo.x;
    // ADR-1492: read before the chain (see the handedness note above): no velocity in a depth-only pass, nor in a lit
    // pass whose velocity target nothing reads this frame (frame.styledGround.w, the live editor only).
    let skipVelocity = depthOnly || frame.styledGround.w > 0.5;
    // A depth-only draw needs the normal only where fs_proc_depth runs a cutout program, which reads it: a masked
    // material whose program writes opacity (ADR-1590, proc.timeInfo.w; uniform per draw).
    // ADR-1591: and the finite-difference normal is needed only when something can bend the surface -- an enabled deformer, the
    // wind bend or an FXL displacement. Without them the chain is the instance and the object matrix, an affine map
    // whose finite-difference normal is nRef (J^-T n) up to rounding, so the two neighbour evaluations are skipped
    // and nRef is the normal. All three tests are uniform per draw; the
    // fourth, whether something presses this copy, is not.
    // ADR-3235: read here with the rest, before the chain (see the handedness note above).
    let pressScale = inst.scale.y * length(object.model[1].xyz);
    let pressWide = object.pressRoot.z * max(abs(inst.scale.x), abs(inst.scale.z)) * length(object.model[0].xyz);
    let pressRoot = (object.model * vec4<f32>(inst.position.xyz, 1.0)).xyz;
    let pressed = !isFiber && !isPoint && plantsPressed(pressRoot, max(max(1.0, pressWide), object.press.z * abs(pressScale)));
    let bends = deforms || proc.windSway.w > 0.5 || pressed ||
                (object.fxA.z != 0.0 && (u32(object.fxA.z + 0.5) & FX_DISPLACE) != 0u);
    let needNormal = (!depthOnly || proc.timeInfo.w > 0.5) && bends;
    // The chain's evaluations. A mesh: the point (0), the two finite-difference neighbours when the normal is
    // wanted (1, 2), last frame's point when the velocity is (3). A point source: its centre now (0) and last frame
    // (1), world deformers only. A fiber: its centre-line point (0), world deformers only.
    var p0 = srcPos;
    var p1 = srcPos;
    var p2 = srcPos;
    var pPrevChain = srcPos;
    for (var k = 0u; k < 4u; k = k + 1u) {
        if (isFiber) {
            if (k > 0u) { continue; }
        } else if (isPoint) {
            if (k > 1u) { continue; }
        } else {
            if ((k == 1u || k == 2u) && !needNormal) { continue; }
            if (k == 3u && skipVelocity) { continue; }
        }
        var src = srcPos;
        var nWorld = nRef;
        var t = now;
        var model = object.model;
        var fromWorld = false;
        if (isFiber) {
            src = fp.centre;
            nWorld = fp.tangent;
            fromWorld = true;
        } else if (isPoint) {
            let prev = k == 1u;
            src = select(cRest, cPrevRest, prev);
            nWorld = toCamera;
            t = select(proc.timeInfo.x, proc.prevInfo.x, prev);
            fromWorld = true;
        } else {
            if (k == 1u) { src = srcPos + t1 * eps; }
            if (k == 2u) { src = srcPos + t2 * eps; }
            let prev = k == 3u;
            if (prev) { model = object.prevModel; }
            t = select(now, proc.prevInfo.x, prev);
        }
        let r = deformRun(src, n, nWorld, inst, t, model, fromWorld);
        if (k == 0u) { p0 = r; }
        if (k == 1u) { p1 = r; }
        if (k == 2u) { p2 = r; }
        if (k == 3u) { pPrevChain = r; }
    }
    if (isFiber) {
        return fiberVertex(in, inst, out, fp, p0); // ADR-1180
    }
    if (isPoint) {
        let c = p0;
        let cPrev = p1;
        let right = frame.cameraRight.xyz;
        let up = frame.cameraUp.xyz;
        let p = c + right * (in.position.x * inst.scale.x) + up * (in.position.y * inst.scale.y);
        out.clip = frame.viewProj * vec4<f32>(p, 1.0);
        out.worldPos = p;
        out.normal = normalize(frame.cameraPos.xyz - c + vec3<f32>(0.0, 0.0, 1e-6));
        let pPrev = cPrev + right * (in.position.x * inst.scale.x) + up * (in.position.y * inst.scale.y);
        out.prevClip = frame.prevViewProj * vec4<f32>(pPrev, 1.0);
        return out;
    }
    if (!needNormal) {
        p1 = p0;
        p2 = p0;
    }

    // ---- ADR-3235: what passes leans on it ----
    // Read at the copy's root; a wide clump where each vertex stands, so it is pressed on the side that was touched.
    var pressPrev = vec3<f32>(0.0);
    if (pressed) {
        let stands = pressReadAt(p0, pressRoot.xz, pressWide);
        p0 = p0 + pressLean(srcPos.y, stands, pressScale, 0);
        if (needNormal) {
            p1 = p1 + pressLean(srcPos.y + t1.y * eps, stands, pressScale, 0);
            p2 = p2 + pressLean(srcPos.y + t2.y * eps, stands, pressScale, 0);
        }
        if (!skipVelocity) {
            let rootPrev = (object.prevModel * vec4<f32>(inst.position.xyz, 1.0)).xyz;
            pressPrev = pressLean(srcPos.y, pressReadAt(pPrevChain, rootPrev.xz, pressWide), pressScale, 1);
        }
    }

    // ---- ADR-055 Tier 0 wind ----
    // The field is sampled ONCE, at the instance's root, because a plant is small compared with
    // every length scale in the field; what varies per vertex is the height profile, which is
    // cheap. The same sample drives p0/p1/p2, so the finite-difference normal picks up the bend's
    // rotation for free rather than needing three more field evaluations.
    var bend = vec2<f32>(0.0);
    var bendPrev = vec2<f32>(0.0);
    if (proc.windSway.w > 0.5) {
        let root = (object.model * vec4<f32>(inst.position.xyz, 1.0)).xyz;
        let w = windSampleAt(root, now - proc.windTiming.x);
        bend = windBend(w, proc.windSway, proc.windTiming, proc.windPlant.w, inst.random, now);
        let wPrev = windSampleAt((object.prevModel * vec4<f32>(inst.position.xyz, 1.0)).xyz,
                                 proc.prevInfo.x - proc.windTiming.x);
        bendPrev = windBend(wPrev, proc.windSway, proc.windTiming, proc.windPlant.w, inst.random,
                            proc.prevInfo.x);
        // ADR-056: a simulated specimen replaces the transfer function's answer with its own. The
        // slot lookup is one storage read per vertex and only for draws that have a live active set;
        // everything downstream is the same arithmetic, which is what makes the switch invisible.
        if (proc.prevInfo.y > 0.5) {
            let slot = plantSlots[recordIndex];
            if (slot != 0u) {
                let d = plantBend[slot - 1u];
                bend = d.xy;
                bendPrev = d.zw;
            }
        }
        p0 = p0 + bendDisplacement(srcPos.y, bend, proc.windTiming, proc.windPlant, inst.scale.y);
        if (needNormal) {
            p1 = p1 + bendDisplacement(srcPos.y + t1.y * eps, bend, proc.windTiming, proc.windPlant,
                                       inst.scale.y);
            p2 = p2 + bendDisplacement(srcPos.y + t2.y * eps, bend, proc.windTiming, proc.windPlant,
                                       inst.scale.y);
        }
    }
    // ---- Effect Library Wave 2 (FXL): the owner's displacement -- Breathing, Organic Pulsation,
    // Motion Smear -- on all three points, so the finite-difference normal below leans with a
    // travelling bulge. Uniform per draw; `fxA.z == 0` (every object no lane effect touches) skips it.
    let p0Rest = p0;
    var fxMoves = false;
    var fxLanes: FxVertexLanes;
    var fxFlags = 0u;
    if (object.fxA.z != 0.0) {
        fxFlags = u32(object.fxA.z + 0.5);
        if ((fxFlags & FX_DISPLACE) != 0u) {
            fxMoves = true;
            fxLanes = fxVertexLanesOf(entityFx[u32(object.fxA.w + 0.5)]);
            p0 = p0 + fxVertexOffset(p0, nRef, now, fxFlags, fxLanes);
            if (needNormal) {
                p1 = p1 + fxVertexOffset(p1, nRef, now, fxFlags, fxLanes);
                p2 = p2 + fxVertexOffset(p2, nRef, now, fxFlags, fxLanes);
            }
        }
    }
    // ADR-2124: a Shockwave's fronts through the world push the instance's vertices (uniform branch), on all three
    // points so the rebuilt normal leans with the push
    let pulsing = frame.pulseInfo.x > 0.5;
    let p0Pulse = p0;
    if (pulsing) {
        p0 = p0 + pulseOffset(p0, false);
        if (needNormal) {
            p1 = p1 + pulseOffset(p1, false);
            p2 = p2 + pulseOffset(p2, false);
        }
    }
    // ADR-1021. cross(J t1, J t2) = det(J) J^-T n: the rebuilt normal is the outward one times the
    // sign of the chain's Jacobian determinant. The deformers are continuous from the identity and
    // do not change that sign; only a mirror does -- the instance scale, the object matrix, or a path
    // deformer run backwards along its spline -- so the flip is taken from those. (It used to be
    // taken from the angle to the *undeformed* normal, which turned any twist past a quarter turn
    // inside out.)
    var nw = cross(p1 - p0, p2 - p0);
    if (!needNormal || dot(nw, nw) < 1e-30) {
        nw = nRef;
    } else {
        nw = normalize(nw);
        if (handedness < 0.0) {
            nw = -nw;
        }
    }

    out.clip = frame.viewProj * vec4<f32>(p0, 1.0);
    out.worldPos = p0;
    out.normal = nw;
    if (skipVelocity) {
        out.prevClip = out.clip; // zero motion: no velocity target, or one nothing reads
        return out;
    }
    // Velocity covers camera, object, instance and deformation motion: the same chain evaluated
    // with last frame's time and last frame's object matrix (ADR-035).
    var pPrev = pPrevChain + pressPrev;
    if (proc.windSway.w > 0.5) {
        pPrev = pPrev + bendDisplacement(srcPos.y, bendPrev, proc.windTiming, proc.windPlant, inst.scale.y);
    }
    if (fxMoves) {
        // At the same point of the owner, at last frame's time: the velocity sees the swell.
        pPrev = pPrev + fxVertexOffset(p0Rest, nRef, proc.prevInfo.x, fxFlags, fxLanes);
    }
    if (pulsing) {
        pPrev = pPrev + pulseOffset(p0Pulse, true);
    }
    out.prevClip = frame.prevViewProj * vec4<f32>(pPrev, 1.0);
    return out;
}

// ---- ADR-1959: the slab fast path ---------------------------------------------------------------
// A lattice of rigid boxes (`"slabs": true`: a box source, no deformer, no wind, no displacement) draws a mesh of three
// quads, the +y, +x and +z faces of the box, and turns each one to the side of the box that faces the camera: a convex
// box shows at most one face per axis, so three quads are the whole visible surface and the other three are never
// shaded. The turn is a half rotation, never a mirror, so the winding stays CCW and back-face culling still holds:
// a side quad goes about y (x, z negated), the top quad about x (y, z negated). Which quad a vertex belongs to is
// its normal. No deformer chain, no wind, no fibre or point paths: what the slab needs, and nothing that makes a
// 12-vertex instance pay for the general case.
// `mode`: 0 the lit pass, 1 the depth prepass, 2 a shadow view. A shadow view turns the quads to the light: its frame
// block carries the view's own `cameraRight` / `cameraUp` (shadow_renderer.cpp), and their cross product points back
// along the view, toward the light; `cameraPos` there is still the camera's, which is the wrong side to choose by.
fn slabVertex(in: VertexIn, instanceIndex: u32, mode: u32) -> ProcVertexOut {
    let depthOnly = mode != 0u;
    var recordIndex = instanceIndex;
    if (proc.fieldInfo.w > 0.5) { recordIndex = visibleIndices[instanceIndex]; }
    let inst = instances[recordIndex];
    var out: ProcVertexOut;
    out.uv = in.uv;
    out.instColor = inst.color;
    var instEmissive = inst.emissive;
    var variation = vec2<f32>(0.0, 1.0);
    if (proc.chroma.w > 0.5) {
        variation = emissionVariationOf(object.emissive.rgb, inst.emissive.rgb);
    }
    if (proc.chroma.x > 0.0) {
        let chromaRoot = (object.model * vec4<f32>(inst.position.xyz, 1.0)).xyz;
        let turns = livingChromaTurns(chromaRoot, proc.timeInfo.x, proc.chroma.x, proc.chroma.y, proc.chroma.z);
        instEmissive = vec4<f32>(livingChromaMultiplier(object.emissive.rgb, instEmissive.rgb, turns), instEmissive.w);
        variation.x = variation.x + turns;
    }
    out.instEmissive = instEmissive;
    out.variation = variation;
    out.instRandom = inst.random;
    out.instIndex = inst.scale.w;
    out.instSides = inst.position.w; // ADR-1995
    out.tileCentre = vec4<f32>(0.0);

    // The camera in the instance's own frame: which side of each axis it is on.
    let centre = (object.model * vec4<f32>(inst.position.xyz, 1.0)).xyz;
    var toCam = frame.cameraPos.xyz - centre;
    if (mode == 2u) {
        toCam = cross(frame.cameraRight.xyz, frame.cameraUp.xyz);
    }
    let objectLinear = mat3x3<f32>(object.model[0].xyz, object.model[1].xyz, object.model[2].xyz);
    let ax = objectLinear * quatRotate(inst.rotation, vec3<f32>(1.0, 0.0, 0.0));
    let ay = objectLinear * quatRotate(inst.rotation, vec3<f32>(0.0, 1.0, 0.0));
    let az = objectLinear * quatRotate(inst.rotation, vec3<f32>(0.0, 0.0, 1.0));
    var p = in.position;
    var n = in.normal;
    // ADR-1959 (amended at CP-A): the far-tile rule. The tile's width in pixels, from the frame's own camera (so the
    // prepass and the lit pass agree to the bit); below proc.windPlant.y pixels the gap closes (the footprint eases
    // out to the lattice pitch, windPlant.xz) and, further below, the sides read as the top (their local height and
    // normal become the top's). A shadow view measures the same way through its own matrices.
    // The tile's size on screen along BOTH of its horizontal axes, and the smaller of the two: at a grazing angle a
    // tile is wide across the view and only a pixel or two deep along it, and it is the depth that aliases.
    let s0 = inst.scale.xyz;
    let pxX = pixelsPerMetreAt(centre, normalize(ax), 0.5) * 2.0 * abs(in.position.x) * length(ax) * abs(s0.x);
    let pxZ = pixelsPerMetreAt(centre, normalize(az), 0.5) * 2.0 * abs(in.position.z) * length(az) * abs(s0.z);
    // ADR-1995: a "tiles" ring measures the LATTICE's pitch on screen (windTiming.z: the finest pitch over this box's
    // width), not its own box, so every ring decides the rule alike where two rings meet and a ring swap changes nothing.
    let widthPx = min(pxX, pxZ) * select(1.0, proc.windTiming.z, proc.windTiming.z > 0.0);
    let farPx = proc.windPlant.y;
    var close = 0.0;
    var flatten = 0.0;
    var sideKeep = smoothstep(3.0, 8.0, widthPx);
    if (proc.windPlant.w > 0.5 && farPx > 0.0) {
        close = 1.0 - smoothstep(0.5 * farPx, farPx, widthPx);
        let sidePx = max(proc.windTiming.x, 1e-3); // CP-A r3: the side rule's threshold (2 x farPx unless set)
        flatten = 1.0 - smoothstep(0.5 * sidePx, sidePx, widthPx);
        sideKeep = 1.0 - flatten;
    }
    if (abs(in.normal.y) > 0.5) {
        if (dot(toCam, ay) < 0.0) { p = vec3<f32>(p.x, -p.y, -p.z); n = vec3<f32>(n.x, -n.y, -n.z); }
    } else if (abs(in.normal.x) > 0.5) {
        if (dot(toCam, ax) < 0.0) { p = vec3<f32>(-p.x, p.y, -p.z); n = vec3<f32>(-n.x, n.y, -n.z); }
    } else {
        if (dot(toCam, az) < 0.0) { p = vec3<f32>(-p.x, p.y, -p.z); n = vec3<f32>(-n.x, n.y, -n.z); }
    }
    // ADR-2004 (CPD-R11): an edge-on side spans the gap in its own plane. A side seen nearly edge-on -- the walls of a
    // column gap running away from the camera -- is a thin band on screen, and the 0.34 m gap between it and the next
    // tile's side in the same plane opens in that band as a slit a pixel or two long: down a slot, a regular lattice
    // of holes onto the faces behind, the dotted line. So a side face whose normal is within proc.windTiming.w of
    // perpendicular to the view (|cos| fully below it, none above twice it) eases its in-plane width out to the pitch,
    // meeting its neighbour's. Seen edge-on the overlap has no area of its own; anything else keeps its gaps. The
    // camera's views only (the prepass and the lit pass, from the same instance centre, so they agree to the bit); a
    // shadow view keeps the gaps.
    var closeX = close;
    var closeZ = close;
    if (proc.windPlant.w > 0.5 && proc.windTiming.w > 0.0 && mode != 2u) {
        let lo = proc.windTiming.w;
        let view = normalize(toCam);
        if (abs(in.normal.x) > 0.5) {
            closeZ = max(closeZ, 1.0 - smoothstep(lo, 2.0 * lo, abs(dot(normalize(ax), view))));
        } else if (abs(in.normal.z) > 0.5) {
            closeX = max(closeX, 1.0 - smoothstep(lo, 2.0 * lo, abs(dot(normalize(az), view))));
        }
    }
    // The gap closes: x and z ease out to the pitch.
    p = vec3<f32>(p.x * mix(1.0, proc.windPlant.x, closeX), p.y, p.z * mix(1.0, proc.windPlant.z, closeZ));
    // The sides read as the top to a program (its local height): a far step's side is a sliver of the top's colour.
    let topY = abs(in.position.y);
    out.localPos = vec3<f32>(p.x, select(p.y, mix(p.y, topY, flatten), abs(in.normal.y) < 0.5), p.z);
    // Diagnostic: the face this vertex belongs to, through the instance colour (top red, x green, z blue; a turned-down
    // top magenta; flattened toward yellow).
    if (proc.windTiming.y > 0.5) {
        var dbg = vec3<f32>(0.0, 0.0, 1.0);
        if (abs(in.normal.y) > 0.5) {
            dbg = select(vec3<f32>(1.0, 0.0, 1.0), vec3<f32>(1.0, 0.0, 0.0), n.y > 0.0);
        } else if (abs(in.normal.x) > 0.5) {
            dbg = vec3<f32>(0.0, 1.0, 0.0);
        }
        if (abs(in.normal.y) < 0.5) {
            dbg = mix(dbg, vec3<f32>(1.0, 1.0, 0.0), flatten);
        }
        out.instColor = vec4<f32>(dbg, out.instColor.a);
    }
    if (proc.windPlant.w > 0.5 && proc.windPlant.x > 1.0001) { // ADR-2008: a tiles slab -- its centre and half width
        out.tileCentre = vec4<f32>(centre, abs(in.position.x) * length(ax) * abs(s0.x));
    }
    let srcPos = (proc.sourceMatrix * vec4<f32>(p, 1.0)).xyz;
    let srcNormal = (proc.sourceNormalMatrix * vec4<f32>(n, 0.0)).xyz;
    let s = inst.scale.xyz;
    let safeScale = select(s, vec3<f32>(1.0), abs(s) < vec3<f32>(1e-8));
    let world = (object.model * vec4<f32>(instancePoint(inst, srcPos), 1.0)).xyz;
    out.clip = frame.viewProj * vec4<f32>(world, 1.0);
    out.worldPos = world;
    out.normal = normalize((object.normalMatrix * vec4<f32>(quatRotate(inst.rotation, srcNormal / safeScale), 0.0)).xyz);
    // ADR-1959 (amended): a side face that is a line of a pixel or two -- a tile a few pixels across, seen at a slant --
    // shades as a sliver of sun or shadow next to its top, and a slope of them strobes into bands of stripes. Below the
    // side threshold the side's normal eases toward the top's. The lit pass only; depth is untouched. It comes before
    // the early return below, because that return also takes the lit pass whenever nothing reads the velocity target
    // (styledGround.w). When the ease sat after it, the sides kept their own normal in every such frame (CP-A r8).
    if (!depthOnly && abs(in.normal.y) < 0.5) {
        let top = normalize((object.normalMatrix * vec4<f32>(quatRotate(inst.rotation, vec3<f32>(0.0, 1.0, 0.0) / safeScale), 0.0)).xyz);
        out.normal = normalize(mix(top, out.normal, sideKeep));
    }
    if (depthOnly || frame.styledGround.w > 0.5) {
        out.prevClip = out.clip;
        return out;
    }
    let prev = (object.prevModel * vec4<f32>(instancePoint(inst, srcPos), 1.0)).xyz;
    out.prevClip = frame.prevViewProj * vec4<f32>(prev, 1.0);
    return out;
}

@vertex
fn vs_slab(in: VertexIn, @builtin(instance_index) instanceIndex: u32) -> ProcVertexOut {
    return slabVertex(in, instanceIndex, 0u);
}

@vertex
fn vs_slab_depth(in: VertexIn, @builtin(instance_index) instanceIndex: u32) -> ProcVertexOut {
    return slabVertex(in, instanceIndex, 1u);
}

@vertex
fn vs_slab_shadow(in: VertexIn, @builtin(instance_index) instanceIndex: u32) -> ProcVertexOut {
    return slabVertex(in, instanceIndex, 2u);
}

@fragment
fn fs_proc(in: ProcVertexOut, @builtin(front_facing) frontFacing: bool) -> SceneOut {
    return procShade(in, frontFacing);
}

// ADR-905: the emissive field's gain on everything a surface emits (1 with no field). One call site of the field
// evaluator for the fragment stage (ADR-1561), shared by fs_proc's procShade and fs_proc_unlit.
fn procEmissionField(worldPos: vec3<f32>, element: f32) -> f32 {
    let emissiveSlot = i32(floor(proc.fieldInfo.x + 0.5));
    if (emissiveSlot < 0) {
        return 1.0;
    }
    fieldElement = element; // ADR-1116
    return 1.0 + proc.fieldInfo.y * fieldScalar(emissiveSlot, worldPos);
}

// ADR-1673: the unlit fast path. A draw the renderer has proved needs none of the lit shading -- an unlit, opaque,
// untextured material with no effect lanes, no refraction, and a program (if any) that reads no screen-space input
// and writes no normal, occlusion or height (scene::unlitFastEligible) -- is drawn by this entry instead of fs_proc.
// It is `shadeSurface`'s unlit branch with nothing else compiled in: the program, the emission lane, the waves, the
// fog. Every value it produces is the one fs_proc produces for such a draw; what it does not do is set up the tangent
// frame, the screen-space geometry, the ambient-occlusion read and the lit paths' registers, which the big entry
// pays for whether or not a draw uses them (about 4.5 ms over a frame-filling sheet at 1080p, Talking Heads stop 5).
@fragment
fn fs_proc_unlit(in: ProcVertexOut, @builtin(front_facing) frontFacing: bool) -> SceneOut {
    let emissionField = procEmissionField(in.worldPos, in.instRandom.w);
    let worldPos = in.worldPos;
    var n = normalize(in.normal);
    if (!frontFacing) {
        n = -n;
    }
    var matColor = object.baseColor;
    var matEmissive = object.emissive;
    var ownEmissiveMul = in.instEmissive.rgb;
    var ownHue = 0.0;
    var ownGain = 1.0;
    let programIndex = materialSelect.program;
    let programRuns = programIndex >= 0 &&
                      materialProgramAdmits(programIndex, in.instRandom, distance(frame.cameraPos.xyz, worldPos));
    if (programRuns) {
        var ctx = materialContextZero();
        ctx.worldPosition = worldPos;
        ctx.localPosition = in.localPos;
        ctx.normal = n;
        ctx.uv = in.uv;
        ctx.objectId = pickIndex(object.ids.x);
        ctx.instanceIndex = in.instIndex;
        ctx.instanceId = in.instColor.a;
        ctx.instanceRandom = in.instRandom;
        ctx.instanceColor = in.instColor;
        ctx.instanceEmissive = in.instEmissive;
        ctx.tileSides = in.instSides; // ADR-1995
        ctx.time = frame.params.x;
        ctx.audio = frame.audio;
        ctx.audioBands = frame.audioBands;
        ctx.beat = frame.beat;
        ctx.tileGlow = frame.tileGlow; // ADR-1963
        ctx.landingGlow = frame.landingGlow; // ADR-1960
        ctx.keyLightDirection = frame.keyLightDirection; // ADR-1967
        ctx.keyLightColor = frame.keyLightColor;
        ctx.skyAmbient = frame.skyAmbient;
        ctx.viewDirection = normalize(frame.cameraPos.xyz - worldPos);
        ctx.depth = distance(frame.cameraPos.xyz, worldPos);
        ctx.occlusion = 1.0;
        ctx.materialId = object.ids.y;
        ctx.materialEmission = vec4<f32>(object.emissive.rgb * in.instEmissive.rgb * object.emissive.w, 1.0);
        var base = materialResultZero();
        base.baseColor = object.baseColor.rgb;
        base.metallic = object.material.y;
        base.roughness = object.material.x;
        base.emission = object.emissive.rgb * object.emissive.w;
        base.opacity = object.baseColor.a;
        let program = evaluateMaterialProgramFast(programIndex, ctx, base);
        matColor = vec4<f32>(program.baseColor, program.opacity);
        matEmissive = vec4<f32>(program.emission, 1.0);
        let programFlags = materialProgramFlags(programIndex);
        if ((programFlags & MAT_FLAG_WRITES_EMISSION) != 0) {
            ownEmissiveMul = vec3<f32>(1.0);
            if ((programFlags & MAT_FLAG_EMISSION_READS_INSTANCE) == 0) {
                ownHue = in.variation.x;
                ownGain = in.variation.y;
            }
        }
    }
    let baseColor = matColor * vec4<f32>(in.instColor.rgb, 1.0);
    var emissive = matEmissive.rgb * ownEmissiveMul * matEmissive.w;
    emissive = emissionLane(emissive, ownHue + object.emission.y, ownGain * object.emission.x * emissionField);
    let fx = wavesAt(worldPos, n, emissive);
    var out: SceneOut;
    out.color = vec4<f32>(applyFog(baseColor.rgb + emissive + fx.radiance, worldPos), 1.0);
    out.normalRoughness = packNormalRoughness(n, 1.0, 2.0);
    out.velocity = screenVelocityAt(in.clip, in.prevClip);
    out.emission = vec4<f32>(baseColor.rgb + emissive + fx.radiance, max(max(object.ids.z, 0.0), fx.bloom));
    out.ids = packIds(object.ids.x, object.ids.y);
    return out;
}

// ADR-1603: the refraction phase. A refractive surface (object.refraction0.x > 0) drawn after the refraction copy
// shows what is behind it: the copy read at the pixel offset along the surface's view-space normal, absorbed per
// channel over the path to what is behind (the linear depth there minus the surface's own, at most refraction0.z
// metres), under `opacity` of its own shaded colour and its Fresnel reflectance. Drawn by fs_proc (no copy: the
// ladder turned refraction off, or the phase did not run), the same surface is its opaque material. ADR-1640: with
// refraction0.w > 0, the copy is read across a spectrum of offsets (chromatic dispersion).
#include "refraction.wgsl" // ADR-1603, shared with entities by ADR-1819

@fragment
fn fs_proc_refract(in: ProcVertexOut, @builtin(front_facing) frontFacing: bool) -> SceneOut {
    var out = procShade(in, frontFacing);
    out.color = vec4<f32>(refractSurface(out.color.rgb, in.normal, frontFacing, in.worldPos, in.clip.xy), out.color.a);
    return out;
}

// ADR-2008 (CPD-R12): the light a beach ball's impacts put on a tile at `c` (world x-z): its own glow, strongest on the
// struck tiles and fading with distance and age, and sparks -- a ring running out from the impact, lighting some tiles
// and not others (a hash per tile and impact), fading with age and with distance to the reach. The caller lays it on
// the tile's outline. Returns the two strengths, (glow, spark), each capped at 2; ADR-2009: the caller lays them on.
fn ballImpactLight(c: vec2<f32>) -> vec2<f32> {
    var glow = 0.0;
    var spark = 0.0;
    let now = frame.params.x;
    let n = min(u32(frame.ballFx2.x + 0.5), 16u);
    for (var i = 0u; i < n; i = i + 1u) {
        let e = frame.ballImpacts[i];
        let a = now - e.z;
        if (a < 0.0) { continue; }
        let r = distance(c, e.xy);
        glow = glow + e.w * exp(-r / max(frame.ballFx.x, 1e-3)) * exp(-a / max(frame.ballFx2.w, 1e-3)) *
                          (1.0 - exp(-a / 0.05));
        if (r < frame.ballFx.z) {
            let d = (r - frame.ballFx.y * a) / max(frame.ballFx2.y, 1e-3);
            let tw = fract(sin(dot(c, vec2<f32>(12.9898, 78.233)) + e.z * 37.719) * 43758.5453);
            spark = spark + e.w * exp(-d * d) * exp(-a / max(frame.ballFx.w, 1e-3)) * (1.0 - r / frame.ballFx.z) *
                                step(0.35, tw) * (0.6 + 0.8 * tw);
        }
    }
    return vec2<f32>(min(glow, 2.0), min(spark, 2.0));
}

fn procShade(in: ProcVertexOut, frontFacing: bool) -> SceneOut {
    // ADR-2008: how far inside its outline this fragment is (metres) and its footprint, taken here in uniform flow
    let tileOff = abs(in.worldPos.xz - in.tileCentre.xz);
    let edgeDist = in.tileCentre.w - max(tileOff.x, tileOff.y);
    let edgeFw = fwidth(edgeDist);
    let emissiveMul = in.instEmissive.rgb;
    var info: MaterialInstanceInfo;
    // ADR-905: the emissive field is a gain on everything the surface emits, after its program --
    // the lane, not the per-channel multiplier a program's emission drops.
    info.emissionField = procEmissionField(in.worldPos, in.instRandom.w);
    info.variation = in.variation;
    info.localPosition = in.localPos;
    info.objectId = pickIndex(object.ids.x);
    info.instanceIndex = in.instIndex;
    info.instanceId = in.instColor.a;
    info.instanceRandom = in.instRandom;
    info.instanceColor = in.instColor;
    info.instanceEmissive = in.instEmissive;
    info.tileSides = in.instSides; // ADR-1995
    let screenUv = in.clip.xy * frame.targetSize.zw;
    // ADR-703: this object's effect lanes; uniform per draw, and zero for every object no lane
    // effect touches, which leaves `shadeSurface` exactly as it was.
    if (object.fxA.z != 0.0) {
        let record = u32(object.fxA.w + 0.5);
        setEntityFxLanes(object.fxA, object.fxB, entityFx[record]);
        if ((u32(object.fxA.z + 0.5) & FX_EXT) != 0u) {
            setEntityFxExt(entityFx[record + 1u]);
        }
    }
    let shaded = shadeSurface(in.worldPos, in.normal, in.uv, frontFacing, in.instColor.rgb, emissiveMul, info,
                              screenUv);
    var out: SceneOut;
    out.color = shaded.color;
    out.normalRoughness = packNormalRoughness(shaded.normal, shaded.roughness, shaded.flags);
    out.velocity = screenVelocityAt(in.clip, in.prevClip);
    out.emission = vec4<f32>(shaded.emission, shaded.bloomWeight);
    // ADR-2008: the balls' impacts light the tops' outlines
    if (in.tileCentre.w > 0.0 && frame.ballFx2.x > 0.5 && in.normal.y > 0.5) {
        // ADR-2009 (CPD-R15): the sparks' band is at least sparkMinPixels wide on screen (ballSpark.w), so a far one
        // still reads; the glow keeps the authored band (at least a pixel).
        let fw = max(edgeFw, 1e-4);
        let band = max(frame.ballFx2.z, edgeFw);
        let sparkBand = max(band, frame.ballSpark.w * edgeFw);
        let outline = 1.0 - smoothstep(band, band + fw, edgeDist);
        let sparkOutline = 1.0 - smoothstep(sparkBand, sparkBand + fw, edgeDist);
        if (sparkOutline > 0.0) {
            let k = ballImpactLight(in.tileCentre.xz) * vec2<f32>(outline, sparkOutline);
            let light = frame.ballGlow.rgb * k.x + frame.ballSpark.rgb * k.y;
            // ADR-2009: tint (ballGlow.w, 0-1) takes the tile's own colour out under the light before adding it, so
            // the impact holds its hue on a bright day tile; 0 adds on top (ADR-2008). The cover saturates early (a
            // strength of 0.25 already takes out 63%), so the outer glow and a faint spark carry the hue too.
            // A part whose gain is 0 is off: it takes nothing out either.
            let on = vec2<f32>(step(1e-6, max(frame.ballGlow.r, max(frame.ballGlow.g, frame.ballGlow.b))),
                               step(1e-6, max(frame.ballSpark.r, max(frame.ballSpark.g, frame.ballSpark.b))));
            let cover = frame.ballGlow.w * (1.0 - exp(-4.0 * dot(k, on)));
            out.color = vec4<f32>(out.color.rgb * (1.0 - cover) + light, out.color.a);
            out.emission = vec4<f32>(out.emission.rgb * (1.0 - cover) + light, out.emission.w);
        }
    }
    out.ids = packIds(object.ids.x, object.ids.y);
    // Effect Library Wave 2: the clip's discard, last, after every derivative (pbr_shade.wgsl).
    if (fxClipDiscard) {
        discard;
    }
    return out;
}

// Depth-only entry for the prepass and the shadow passes: the same vertex stage, so the depth
// matches the lit pass and instanced procedural geometry casts shadows (ADR-034).
@fragment
fn fs_proc_depth(in: ProcVertexOut) {
    // Effect Library Wave 2 (FXL): the owner's clip, as the lit pass makes it, so a dissolving
    // saucer's shadow dissolves with it. Decided here (uniform gate), discarded after the alpha
    // test's texture sample -- a discard may not precede a derivative (pbr_shade.wgsl).
    var clipped = false;
    if (object.fxA.z != 0.0 && (u32(object.fxA.z + 0.5) & FX_CLIP) != 0u) {
        setEntityFxLanes(object.fxA, object.fxB, entityFx[u32(object.fxA.w + 0.5)]);
        clipped = fxClipped(in.worldPos);
    }
    if (object.flags.x > 0.5 && object.flags.x < 1.5) {
        var opacity = object.baseColor.a;
        if ((u32(object.flags.w + 0.5) & 1u) != 0u) {
            opacity *= textureSample(baseColorTex, materialSampler, in.uv).a;
        }
        // ADR-1371: a masked material whose program writes opacity is cut by the program here too, as the lit
        // pass cuts it (pbr_shade.wgsl): otherwise the prepass keeps the whole surface's depth, and where the lit
        // pass discards, what lies behind fails the depth test and the cleared colour shows through. The context
        // is the lit pass's, less the screen-space inputs (curvature, cavity, occlusion, footprint: 0 here), which
        // need derivatives; a cutout program should not read them. The program runs only on masked draws.
        // ADR-1590: only a program that writes opacity can cut (proc.timeInfo.w, uniform per draw); any other leaves
        // the material's opacity, so running it here changed nothing but the cost.
        let programIndex = materialSelect.program;
        if (proc.timeInfo.w > 0.5 && programIndex >= 0 &&
            materialProgramAdmits(programIndex, in.instRandom, distance(frame.cameraPos.xyz, in.worldPos))) {
            var ctx = materialContextZero();
            ctx.worldPosition = in.worldPos;
            ctx.localPosition = in.localPos;
            ctx.normal = normalize(in.normal);
            ctx.uv = in.uv;
            ctx.objectId = pickIndex(object.ids.x);
            ctx.instanceIndex = in.instIndex;
            ctx.instanceId = in.instColor.a;
            ctx.instanceRandom = in.instRandom;
            ctx.instanceColor = in.instColor;
            ctx.instanceEmissive = in.instEmissive;
            ctx.tileSides = in.instSides; // ADR-1995
            ctx.time = frame.params.x;
            ctx.audio = frame.audio;
            ctx.audioBands = frame.audioBands;
            ctx.beat = frame.beat;
            ctx.tileGlow = frame.tileGlow; // ADR-1963
            ctx.landingGlow = frame.landingGlow; // ADR-1960
            ctx.keyLightDirection = frame.keyLightDirection; // ADR-1967
            ctx.keyLightColor = frame.keyLightColor;
            ctx.skyAmbient = frame.skyAmbient;
            ctx.viewDirection = normalize(frame.cameraPos.xyz - in.worldPos);
            ctx.depth = distance(frame.cameraPos.xyz, in.worldPos);
            ctx.materialEmission = vec4<f32>(object.emissive.rgb * in.instEmissive.rgb * object.emissive.w, 1.0);
            var base = materialResultZero();
            base.baseColor = object.baseColor.rgb;
            base.metallic = object.material.y;
            base.roughness = object.material.x;
            base.emission = object.emissive.rgb * object.emissive.w;
            base.opacity = object.baseColor.a;
            var programOpacity = evaluateMaterialProgram(programIndex, ctx, base).opacity;
            if ((u32(object.flags.w + 0.5) & 1u) != 0u) {
                programOpacity *= opacity / max(object.baseColor.a, 1e-6);
            }
            opacity = programOpacity;
        }
        if (opacity < object.flags.y) {
            discard;
        }
    }
    if (clipped) {
        discard;
    }
}

// ---- ADR-1073: wire lines ------------------------------------------------------------------------
//
// The edge list of the source mesh (scene/wire_edges.hpp), drawn instanced like the surface. Each
// endpoint goes through the same steps as vs_proc's p0: the source transform, the deformer chain, the
// instance, the object, the world deformers, the Tier 0/1 wind bend and the FXL displacement -- so a
// line stays on the edge it outlines however the surface moves. Point sources draw no lines (the CPU
// never issues the draw).
#include "wire.wgsl"

fn wireSurfacePoint(pIn: vec3<f32>, nIn: vec3<f32>, inst: InstanceRecord, recordIndex: u32) -> vec3<f32> {
    let srcPos = (proc.sourceMatrix * vec4<f32>(pIn, 1.0)).xyz;
    let srcNormal = (proc.sourceNormalMatrix * vec4<f32>(nIn, 0.0)).xyz;
    let n = normalize(select(srcNormal, nIn, dot(srcNormal, srcNormal) < 1e-20));
    let s = inst.scale.xyz;
    let safeScale = select(s, vec3<f32>(1.0), abs(s) < vec3<f32>(1e-8));
    let nInst = quatRotate(inst.rotation, n / safeScale);
    let nRef = normalize((object.normalMatrix * vec4<f32>(nInst, 0.0)).xyz);
    let now = proc.timeInfo.x;
    var p = deformChain(srcPos, n, nRef, inst, now, object.model);
    let asks = pressReadAt(p, (object.model * vec4<f32>(inst.position.xyz, 1.0)).xz,
                           object.pressRoot.z * max(abs(s.x), abs(s.z)) * length(object.model[0].xyz));
    if (plantsPressed(asks, 0.0)) {
        p = p + pressLean(srcPos.y, asks, s.y * length(object.model[1].xyz), 0);
    }
    if (proc.windSway.w > 0.5) {
        let root = (object.model * vec4<f32>(inst.position.xyz, 1.0)).xyz;
        let w = windSampleAt(root, now - proc.windTiming.x);
        var bend = windBend(w, proc.windSway, proc.windTiming, proc.windPlant.w, inst.random, now);
        if (proc.prevInfo.y > 0.5) {
            let slot = plantSlots[recordIndex];
            if (slot != 0u) {
                bend = plantBend[slot - 1u].xy;
            }
        }
        p = p + bendDisplacement(srcPos.y, bend, proc.windTiming, proc.windPlant, inst.scale.y);
    }
    if (object.fxA.z != 0.0) {
        let fxFlags = u32(object.fxA.z + 0.5);
        if ((fxFlags & FX_DISPLACE) != 0u) {
            let lanes = fxVertexLanesOf(entityFx[u32(object.fxA.w + 0.5)]);
            p = p + fxVertexOffset(p, nRef, now, fxFlags, lanes);
        }
    }
    return p;
}

@vertex
fn vs_proc_wire(in: WireVertexIn, @builtin(instance_index) instanceIndex: u32) -> WireVertexOut {
    var recordIndex = instanceIndex;
    if (proc.fieldInfo.w > 0.5) { recordIndex = visibleIndices[instanceIndex]; }
    let inst = instances[recordIndex];
    let pThis = wireSurfacePoint(in.position, in.normal, inst, recordIndex);
    let pOther = wireSurfacePoint(in.otherPosition, in.otherNormal, inst, recordIndex);
    return wireExpand(pThis, pOther, in.corner, proc.prevInfo.w);
}

// Colour and emission blend over the frame (the line glows through the bloom); the normal, velocity and
// identifier targets are write-masked off, so they keep the surface's.
@fragment
fn fs_proc_wire(in: WireVertexOut) -> SceneOut {
    let a = wireCoverage(in) * clamp(proc.wire.w, 0.0, 1.0);
    if (a <= 0.0) {
        discard;
    }
    var out: SceneOut;
    out.color = vec4<f32>(applyFog(proc.wire.rgb, in.worldPos), a);
    out.normalRoughness = vec4<f32>(0.0);
    out.velocity = vec2<f32>(0.0);
    out.emission = vec4<f32>(proc.wire.rgb, a);
    out.ids = 0u;
    return out;
}
