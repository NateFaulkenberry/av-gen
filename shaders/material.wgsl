// Procedural materials on the GPU (ADR-030, layered in ADR-036): the WGSL transliteration of
// scene::evaluateMaterialProgram (src/scene/material_program.cpp). A packed MaterialProgramGpu
// (11168 bytes: a 160-byte header (ADR-3150; 112 since ADR-1642), 4 layer records of 64 bytes and 96 ops of 112 bytes (ADR-1863),
// scene::packMaterialProgram) per slot in a *storage* MaterialProgramBlock;
// evaluateMaterialProgram(slot, ctx, base) runs the base's ops over a register file of 8 vec4s
// (all zero at entry), reads the outputs, then runs and composites each layer, with a register
// index of -1 meaning "keep the material's own value" (the matching field of `base`).
// tests/rendering/test_material_gpu.cpp compares the two sides within 1e-4 (noise-based 1e-3).
// The exact per-op formulas are in docs/procedural-materials.md.
//
// The including module declares the binding itself, e.g.
//   @group(2) @binding(6) var<storage, read> materialPrograms: MaterialProgramBlock;
// and must also have included fields.wgsl (Field ops call fieldScalar / fieldVector / fieldColor /
// fieldTypeOf, and fbm3 / voronoiF1 come from the noise.wgsl it pulls in). This file includes
// color.wgsl; do not include that a second time.
#include "color.wgsl"

struct MaterialOpGpu {
    kind: u32,                    // MaterialOpKind, enum order (MAT_OP_* below)
    input: u32,                   // MaterialInput, enum order (MAT_IN_* below)
    seed: u32,                    // noise / voronoi lattice seed
    fieldSlot: i32,               // Field op: the FieldBlock slot, -1 when unresolved
    registers: vec4<i32>,         // dst, srcA, srcB, srcC
    value: f32,                   // the scalar `f`
    fieldOrdinal: i32,            // Field op: which of MaterialProgramGpu.fieldSlots, -1 = none
    pad0: f32,
    pad1: f32,
    constant: vec4<f32>,
    constant2: vec4<f32>,
    constant3: vec4<f32>,
    constant4: vec4<f32>,
};

// One layer over the base (ADR-036); mirrors scene::MaterialLayerGpu.
struct MaterialLayerGpu {
    outputs: vec4<i32>,           // baseColor, metallic, roughness, emission registers (-1 = leave alone)
    aux: vec4<i32>,               // normal, occlusion, mask, height registers
    range: vec4<i32>,             // firstOp, opCount, 0, 0
    params: vec4<f32>,            // emissionIntensity, blendRange, 0, 0
};

struct MaterialProgramGpu {
    outputs: vec4<i32>,           // baseColor, metallic, roughness, emission registers (-1 = keep)
    opacityCountPad: vec4<i32>,   // opacity register, base op count, layer count, 0
    emissionIntensityPad: vec4<f32>,
    aux: vec4<i32>,               // normal, occlusion, height registers, total op count
    fieldSlots: vec4<i32>,        // FieldBlock slot of each distinct field named, -1 = unused
    flags: vec4<i32>,             // ADR-904: x = MAT_FLAG_WRITES_EMISSION | MAT_FLAG_EMISSION_READS_INSTANCE
    textureOps: vec4<i32>,        // ADR-1642: op index of each texture op (-1 = none), sampled into fields slot 4 + k
    // ADR-3150 (scene::MaterialRelief): x, y = the op index of the ground's and the rock's height-carrying colour op
    // (-1 = flat), z = 1 with a rock layer, w = 1 when the program has a relief
    relief: vec4<i32>,
    reliefDepth: vec4<f32>,       // ground depth (m), rock depth (m), cover, softness
    reliefSlope: vec4<f32>,       // slope low, slope high, 0, 0
    layers: array<MaterialLayerGpu, 4>,
    ops: array<MaterialOpGpu, 96>,
};

// Mirrors rendering::MaterialProgramBlock (16 + 64 x 11168 bytes: 64 slots since ADR-2122, 96 ops since ADR-1863, the
// 160-byte header since ADR-3150; a storage buffer since ADR-036).
struct MaterialProgramBlock {
    count: u32,
    pad0: u32,
    pad1: u32,
    pad2: u32,
    programs: array<MaterialProgramGpu, 64>, // ADR-2122
};

const MAT_MAX_OPS: u32 = 96u;
const MAT_MAX_LAYERS: u32 = 4u;
const MAT_MAX_FIELDS: u32 = 4u;   // scene::kMaxMaterialFields
const MAT_MAX_PROGRAMS: i32 = 64; // ADR-2122 (32 since ADR-1675) (was 16, ADR-1290; 8 before that)
const MAT_REGISTERS: i32 = 8;

const MAT_OP_INPUT: u32 = 0u;
const MAT_OP_CONSTANT: u32 = 1u;
const MAT_OP_GRADIENT: u32 = 2u;
const MAT_OP_NOISE: u32 = 3u;
const MAT_OP_VORONOI: u32 = 4u;
const MAT_OP_FRESNEL: u32 = 5u;
const MAT_OP_RAMP: u32 = 6u;
const MAT_OP_REMAP: u32 = 7u;
const MAT_OP_MULTIPLY: u32 = 8u;
const MAT_OP_ADD: u32 = 9u;
const MAT_OP_MIX: u32 = 10u;
const MAT_OP_MIXBY: u32 = 11u;
const MAT_OP_POWER: u32 = 12u;
const MAT_OP_SMOOTHSTEP: u32 = 13u;
const MAT_OP_THRESHOLD: u32 = 14u;
const MAT_OP_HUESHIFT: u32 = 15u;
const MAT_OP_SATURATE: u32 = 16u;
const MAT_OP_PALETTE: u32 = 17u;
const MAT_OP_FIELD: u32 = 18u;
const MAT_OP_TRIPLANAR: u32 = 19u;
const MAT_OP_WORLD_PROJECT: u32 = 20u;
const MAT_OP_OBJECT_PROJECT: u32 = 21u;
const MAT_OP_HEIGHT_BLEND: u32 = 22u;
const MAT_OP_DETAIL_NORMAL: u32 = 23u;
const MAT_OP_CURVATURE_MASK: u32 = 24u;
const MAT_OP_EDGE_WEAR: u32 = 25u;
const MAT_OP_DECAL_BOX: u32 = 26u;
const MAT_OP_ANISOTROPY: u32 = 27u;
const MAT_OP_ROUGHNESS_FILTER: u32 = 28u;
const MAT_OP_MICRO_DETAIL: u32 = 29u;
const MAT_OP_SWIZZLE: u32 = 30u;
const MAT_OP_VORONOI_EDGE: u32 = 31u; // ADR-1069
const MAT_OP_QUANTIZE: u32 = 32u;     // ADR-1162
const MAT_OP_OKLAB_RAMP: u32 = 33u;   // ADR-1470
const MAT_OP_TEXTURE_TRIPLANAR: u32 = 34u;        // ADR-1642
const MAT_OP_TEXTURE_TRIPLANAR_NORMAL: u32 = 35u; // ADR-1642
const MAT_OP_TILE_BORDER: u32 = 36u;              // ADR-1976
const MAT_OP_TILE_CONTOUR: u32 = 37u;             // ADR-1970
const MAT_MAX_TEXTURE_OPS: i32 = 4;               // scene::kMaxMaterialTextureOps
// ADR-1642: whether this pipeline samples program textures. False (the default, and every pipeline but the entity
// pass's textured variants): the texture pre-pass is compiled out and texture ops read colour 1 and a flat normal.
// A pipeline-time constant rather than a branch because the pre-pass's code, present at all, cost every program,
// textured or not: +23% in the interpreter's compute A/B, +2 ms on a frame-filling 4K ground (ADR-1642).
override MAT_PROGRAM_TEXTURES: bool = false;

fn matPick(v: vec4<f32>, index: f32) -> f32 {
    return v[clamp(i32(index), 0, 3)];
}

const MAT_IN_WORLD_POSITION: u32 = 0u;
const MAT_IN_LOCAL_POSITION: u32 = 1u;
const MAT_IN_NORMAL: u32 = 2u;
const MAT_IN_UV: u32 = 3u;
const MAT_IN_OBJECT_ID: u32 = 4u;
const MAT_IN_INSTANCE_INDEX: u32 = 5u;
const MAT_IN_INSTANCE_ID: u32 = 6u;
const MAT_IN_INSTANCE_RANDOM: u32 = 7u;
const MAT_IN_INSTANCE_COLOR: u32 = 8u;
const MAT_IN_INSTANCE_EMISSIVE: u32 = 9u;
const MAT_IN_TIME: u32 = 10u;
const MAT_IN_AUDIO: u32 = 11u;
const MAT_IN_AUDIO_BANDS: u32 = 12u;
const MAT_IN_BEAT_PHASE: u32 = 13u;
const MAT_IN_VIEW_DIRECTION: u32 = 14u;
const MAT_IN_DEPTH: u32 = 15u;
const MAT_IN_CURVATURE: u32 = 16u;
const MAT_IN_CONVEXITY: u32 = 17u;
const MAT_IN_CONCAVITY: u32 = 18u;
const MAT_IN_CAVITY: u32 = 19u;
const MAT_IN_OCCLUSION: u32 = 20u;
const MAT_IN_HEIGHT: u32 = 21u;
const MAT_IN_NORMAL_VARIANCE: u32 = 22u;
const MAT_IN_OBJECT_POSITION: u32 = 23u;
const MAT_IN_TRIPLANAR_WEIGHTS: u32 = 24u;
const MAT_IN_CAMERA_DISTANCE: u32 = 25u;
const MAT_IN_MATERIAL_ID: u32 = 26u;
const MAT_IN_FOOTPRINT: u32 = 27u;
const MAT_IN_MATERIAL_EMISSION: u32 = 28u; // ADR-904
const MAT_IN_TILE_GLOW: u32 = 29u; // ADR-1963
const MAT_IN_LANDING_GLOW: u32 = 30u; // ADR-1960
const MAT_IN_WATER_BODY: u32 = 31u;   // ADR-1965
const MAT_IN_KEY_LIGHT_DIRECTION: u32 = 32u; // ADR-1967
const MAT_IN_KEY_LIGHT_COLOR: u32 = 33u;
const MAT_IN_SKY_AMBIENT: u32 = 34u;

// ADR-904: the bits of MaterialProgramGpu.flags.x (scene::kMaterialWritesEmission and
// scene::kMaterialEmissionReadsInstance).
const MAT_FLAG_WRITES_EMISSION: i32 = 1;
const MAT_FLAG_EMISSION_READS_INSTANCE: i32 = 2;

// The per-fragment inputs, exactly scene::MaterialContext.
struct MaterialContext {
    worldPosition: vec3<f32>,
    localPosition: vec3<f32>,
    normal: vec3<f32>,
    uv: vec2<f32>,
    objectId: f32,
    instanceIndex: f32,
    instanceId: f32,
    instanceRandom: vec4<f32>,
    instanceColor: vec4<f32>,
    instanceEmissive: vec4<f32>,
    // ADR-1995: a "tiles" record's contour side dimming, side i (+x, -x, +z, -z) in 63rds x 64^i (0 = full strength);
    // the tileContour op draws a flagged side that much weaker.
    tileSides: f32,
    time: f32,
    audio: vec4<f32>,
    audioBands: vec4<f32>,
    beat: vec4<f32>,
    tileGlow: vec4<f32>, // ADR-1963
    landingGlow: vec4<f32>, // ADR-1960
    keyLightDirection: vec4<f32>, // ADR-1967
    keyLightColor: vec4<f32>,
    skyAmbient: vec4<f32>,
    viewDirection: vec3<f32>,
    depth: f32,
    // ADR-036 geometric inputs; the caller derives these from screen-space derivatives and the
    // GTAO target (see materialGeometry() in pbr_shade.wgsl).
    curvature: f32,
    cavity: f32,
    occlusion: f32,
    height: f32,
    normalVariance: f32,
    footprint: f32,
    // ADR-1976: local units per pixel along local x and z (fwidth of the local position), for tileBorder; 0 = unknown.
    localFootprint: vec2<f32>,
    materialId: f32,
    // ADR-904: the material's emission as this instance shows it with no program -- emissive colour
    // x intensity x the instance's multiplier (rgb), w = 1.
    materialEmission: vec4<f32>,
    // ADR-1642: the first two columns of the tangent frame the caller applies a program's tangent-space normal in
    // (the third is `normal`); zero = none, and the texture-normal op answers (0, 0, 1).
    tangent: vec3<f32>,
    bitangent: vec3<f32>,
};

// The material values a program reads from (`base`) and writes (scene::MaterialResult without
// the register file, which the shader keeps in a local).
struct MaterialResult {
    baseColor: vec3<f32>,
    metallic: f32,
    roughness: f32,
    emission: vec3<f32>,
    opacity: f32,
    normal: vec3<f32>,   // tangent space; (0, 0, 1) = unperturbed
    occlusion: f32,
    height: f32,
};

// The register file. Eight vec4s, and deliberately *not* an array: a dynamically indexed local
// array cannot live in registers, so on Metal it becomes thread-private indexable memory, and
// `regs[dst] = f(regs[srcA], ...)` then becomes a loop-carried dependency through memory whose very
// addresses arrive from another load. That chain -- not the arithmetic, and not the op fetch --
// was a third of the interpreter's cost: see ADR-050 and the probes in
// tests/rendering/test_material_perf.cpp. Named fields plus a select tree keep the file in
// registers and turn the chain into ALU.
struct MatRegs {
    r0: vec4<f32>,
    r1: vec4<f32>,
    r2: vec4<f32>,
    r3: vec4<f32>,
    r4: vec4<f32>,
    r5: vec4<f32>,
    r6: vec4<f32>,
    r7: vec4<f32>,
};

// The program's distinct field samples, one per fieldSlots entry, then (ADR-1642) its texture ops' samples, one per
// textureOps entry: f0..f3 the fields, f4..f7 the textures. Again not an array: the point of the pre-pass is to keep
// the field evaluator and the texture reads out of the interpreter's loop, and putting their results in indexable
// memory would give back what that buys.
struct MatFields {
    f0: vec4<f32>,
    f1: vec4<f32>,
    f2: vec4<f32>,
    f3: vec4<f32>,
    f4: vec4<f32>,
    f5: vec4<f32>,
    f6: vec4<f32>,
    f7: vec4<f32>,
};

fn matFieldsZero() -> MatFields {
    return MatFields(vec4<f32>(0.0), vec4<f32>(0.0), vec4<f32>(0.0), vec4<f32>(0.0), vec4<f32>(0.0),
                     vec4<f32>(0.0), vec4<f32>(0.0), vec4<f32>(0.0));
}

fn matFieldGet(f: MatFields, index: i32) -> vec4<f32> {
    if (index < 0) {
        return vec4<f32>(0.0);   // more distinct fields than kMaxMaterialFields, or none at all
    }
    let i = index & 7;
    let h0 = select(f.f0, f.f1, (i & 1) != 0);
    let h1 = select(f.f2, f.f3, (i & 1) != 0);
    let h2 = select(f.f4, f.f5, (i & 1) != 0);
    let h3 = select(f.f6, f.f7, (i & 1) != 0);
    let q0 = select(h0, h1, (i & 2) != 0);
    let q1 = select(h2, h3, (i & 2) != 0);
    return select(q0, q1, (i & 4) != 0);
}

fn matFieldSet(f: ptr<function, MatFields>, index: i32, v: vec4<f32>) {
    let i = index & 7;
    (*f).f0 = select((*f).f0, v, i == 0);
    (*f).f1 = select((*f).f1, v, i == 1);
    (*f).f2 = select((*f).f2, v, i == 2);
    (*f).f3 = select((*f).f3, v, i == 3);
    (*f).f4 = select((*f).f4, v, i == 4);
    (*f).f5 = select((*f).f5, v, i == 5);
    (*f).f6 = select((*f).f6, v, i == 6);
    (*f).f7 = select((*f).f7, v, i == 7);
}

fn matRegsZero() -> MatRegs {
    return MatRegs(vec4<f32>(0.0), vec4<f32>(0.0), vec4<f32>(0.0), vec4<f32>(0.0), vec4<f32>(0.0),
                   vec4<f32>(0.0), vec4<f32>(0.0), vec4<f32>(0.0));
}

// A balanced select tree: seven selects, branch-free, no memory. Callers have already checked the
// index is 0..7 (materialRegisterInRange); the mask makes an unchecked one wrap rather than fault.
fn matGet(regs: MatRegs, index: i32) -> vec4<f32> {
    let i = index & 7;
    let h0 = select(regs.r0, regs.r1, (i & 1) != 0);
    let h1 = select(regs.r2, regs.r3, (i & 1) != 0);
    let h2 = select(regs.r4, regs.r5, (i & 1) != 0);
    let h3 = select(regs.r6, regs.r7, (i & 1) != 0);
    let q0 = select(h0, h1, (i & 2) != 0);
    let q1 = select(h2, h3, (i & 2) != 0);
    return select(q0, q1, (i & 4) != 0);
}

fn matSet(regs: ptr<function, MatRegs>, index: i32, v: vec4<f32>) {
    let i = index & 7;
    (*regs).r0 = select((*regs).r0, v, i == 0);
    (*regs).r1 = select((*regs).r1, v, i == 1);
    (*regs).r2 = select((*regs).r2, v, i == 2);
    (*regs).r3 = select((*regs).r3, v, i == 3);
    (*regs).r4 = select((*regs).r4, v, i == 4);
    (*regs).r5 = select((*regs).r5, v, i == 5);
    (*regs).r6 = select((*regs).r6, v, i == 6);
    (*regs).r7 = select((*regs).r7, v, i == 7);
}

fn materialContextZero() -> MaterialContext {
    var ctx: MaterialContext;
    ctx.worldPosition = vec3<f32>(0.0);
    ctx.localPosition = vec3<f32>(0.0);
    ctx.normal = vec3<f32>(0.0, 1.0, 0.0);
    ctx.uv = vec2<f32>(0.0);
    ctx.objectId = 0.0;
    ctx.instanceIndex = 0.0;
    ctx.instanceId = 0.0;
    ctx.instanceRandom = vec4<f32>(0.0);
    ctx.instanceColor = vec4<f32>(1.0);
    ctx.instanceEmissive = vec4<f32>(0.0);
    ctx.tileSides = 0.0;
    ctx.time = 0.0;
    ctx.audio = vec4<f32>(0.0);
    ctx.audioBands = vec4<f32>(0.0);
    ctx.beat = vec4<f32>(0.0);
    ctx.tileGlow = vec4<f32>(1.0);
    ctx.landingGlow = vec4<f32>(0.0);
    ctx.keyLightDirection = vec4<f32>(0.0, 1.0, 0.0, 0.0); // ADR-1967
    ctx.keyLightColor = vec4<f32>(0.0);
    ctx.skyAmbient = vec4<f32>(0.0);
    ctx.viewDirection = vec3<f32>(0.0, 0.0, 1.0);
    ctx.depth = 0.0;
    ctx.curvature = 0.0;
    ctx.cavity = 0.0;
    ctx.occlusion = 1.0;
    ctx.height = 0.0;
    ctx.normalVariance = 0.0;
    ctx.footprint = 0.0;
    ctx.localFootprint = vec2<f32>(0.0);
    ctx.materialId = 0.0;
    ctx.materialEmission = vec4<f32>(0.0);
    ctx.tangent = vec3<f32>(0.0);
    ctx.bitangent = vec3<f32>(0.0);
    return ctx;
}

fn materialResultZero() -> MaterialResult {
    var r: MaterialResult;
    r.baseColor = vec3<f32>(1.0);
    r.metallic = 0.0;
    r.roughness = 0.5;
    r.emission = vec3<f32>(0.0);
    r.opacity = 1.0;
    r.normal = vec3<f32>(0.0, 0.0, 1.0);
    r.occlusion = 1.0;
    r.height = 0.0;
    return r;
}

// ---- helpers (the CPU's saturate1 / mix4 / smoothstep1 / std::pow) --------------------------------

fn matMix4(a: vec4<f32>, b: vec4<f32>, t: f32) -> vec4<f32> {
    return a * (1.0 - t) + b * t;
}

// std::pow with pow(0, 0) == 1 (WGSL leaves that case to the implementation).
fn matPow1(b: f32, e: f32) -> f32 {
    if (b == 0.0 && e == 0.0) {
        return 1.0;
    }
    return pow(b, e);
}

fn matPow4(b: vec4<f32>, e: f32) -> vec4<f32> {
    return vec4<f32>(matPow1(b.x, e), matPow1(b.y, e), matPow1(b.z, e), matPow1(b.w, e));
}

// smoothstep(e0, e1, x) with the CPU's degenerate case: e0 == e1 is step(e0, x).
fn matSmoothstep1(e0: f32, e1: f32, x: f32) -> f32 {
    if (e0 == e1) {
        return select(1.0, 0.0, x < e0);
    }
    let t = saturate((x - e0) / (e1 - e0));
    return t * t * (3.0 - 2.0 * t);
}

fn matSmoothstep4(e0: f32, e1: f32, a: vec4<f32>) -> vec4<f32> {
    return vec4<f32>(matSmoothstep1(e0, e1, a.x), matSmoothstep1(e0, e1, a.y), matSmoothstep1(e0, e1, a.z),
                     matSmoothstep1(e0, e1, a.w));
}

// ADR-1470, scene::oklabRamp4: four stops blended in OKLab (rgb; w linear). Clamped: stops at 0, 1/3, 2/3, 1.
// Cyclic: t = fract(t), stops at 0, 1/4, 1/2, 3/4 and the first again at 1. The packer has already converted the
// stops to OKLab (packMaterialProgram), so this mixes Lab and converts back once: mixOklab's result, no cube roots.
fn matOklabRamp4(c0: vec4<f32>, c1: vec4<f32>, c2: vec4<f32>, c3: vec4<f32>, tIn: f32, cyclic: bool) -> vec4<f32> {
    var x = clamp(tIn, 0.0, 1.0);
    var segments = 3.0;
    if (cyclic) {
        x = tIn - floor(tIn);
        segments = 4.0;
    }
    let s = x * segments;
    let i = min(floor(s), segments - 1.0);
    let u = s - i;
    var a = c0;
    var b = c1;
    if (i >= 3.0) {
        a = c3;
        b = c0;
    } else if (i >= 2.0) {
        a = c2;
        b = c3;
    } else if (i >= 1.0) {
        a = c1;
        b = c2;
    }
    return vec4<f32>(clampPositive(oklabToRgb(a.xyz * (1.0 - u) + b.xyz * u)), a.w + (b.w - a.w) * u);
}

fn matSafeNormalize(v: vec3<f32>, fallback: vec3<f32>) -> vec3<f32> {
    let len2 = dot(v, v);
    if (len2 > 1e-12) {
        return v * inverseSqrt(len2);
    }
    return fallback;
}

// scene::heightBlendWeight.
fn matHeightBlend(baseHeight: f32, layerHeight: f32, mask: f32, range: f32) -> f32 {
    let m = saturate(mask);
    let a1 = baseHeight + (1.0 - m);
    let a2 = layerHeight + m;
    let top = max(a1, a2) - max(range, 1e-4);
    let b1 = max(a1 - top, 0.0);
    let b2 = max(a2 - top, 0.0);
    return b2 / max(b1 + b2, 1e-6);
}

// scene::triplanarWeights.
fn matTriplanarWeights(n: vec3<f32>, sharpness: f32) -> vec3<f32> {
    var p = sharpness;
    if (p <= 0.0) {
        p = 4.0;
    }
    let w = vec3<f32>(matPow1(abs(n.x), p), matPow1(abs(n.y), p), matPow1(abs(n.z), p));
    let sum = w.x + w.y + w.z;
    if (sum <= 1e-8) {
        return vec3<f32>(1.0 / 3.0);
    }
    return w / sum;
}

// scene::reorientNormal (Barre-Brisebois & Hill 2012).
fn matReorientNormal(base: vec3<f32>, detail: vec3<f32>) -> vec3<f32> {
    let t = base + vec3<f32>(0.0, 0.0, 1.0);
    let u = detail * vec3<f32>(-1.0, -1.0, 1.0);
    let r = t * (dot(t, u) / max(t.z, 1e-5)) - u;
    return matSafeNormalize(r, vec3<f32>(0.0, 0.0, 1.0));
}

// A decal box's per-axis falloff: 1 inside, 0 outside, `soft` wide at the boundary.
fn matDecalFalloff(q: f32, soft: f32) -> f32 {
    if (soft <= 1e-6) {
        return select(0.0, 1.0, q <= 1.0);
    }
    return matSmoothstep1(1.0, 1.0 - soft, q);
}

fn materialInputValue(input: u32, ctx: MaterialContext) -> vec4<f32> {
    if (input == MAT_IN_WORLD_POSITION) {
        return vec4<f32>(ctx.worldPosition, 1.0);
    }
    if (input == MAT_IN_LOCAL_POSITION || input == MAT_IN_OBJECT_POSITION) {
        return vec4<f32>(ctx.localPosition, 1.0);
    }
    if (input == MAT_IN_NORMAL) {
        return vec4<f32>(ctx.normal, 0.0);
    }
    if (input == MAT_IN_UV) {
        return vec4<f32>(ctx.uv, 0.0, 0.0);
    }
    if (input == MAT_IN_OBJECT_ID) {
        return vec4<f32>(ctx.objectId);
    }
    if (input == MAT_IN_INSTANCE_INDEX) {
        return vec4<f32>(ctx.instanceIndex);
    }
    if (input == MAT_IN_INSTANCE_ID) {
        return vec4<f32>(ctx.instanceId);
    }
    if (input == MAT_IN_INSTANCE_RANDOM) {
        return ctx.instanceRandom;
    }
    if (input == MAT_IN_INSTANCE_COLOR) {
        return ctx.instanceColor;
    }
    if (input == MAT_IN_INSTANCE_EMISSIVE) {
        return ctx.instanceEmissive;
    }
    if (input == MAT_IN_TIME) {
        return vec4<f32>(ctx.time);
    }
    if (input == MAT_IN_AUDIO) {
        return ctx.audio;
    }
    if (input == MAT_IN_AUDIO_BANDS) {
        return ctx.audioBands;
    }
    if (input == MAT_IN_BEAT_PHASE) {
        return ctx.beat;
    }
    if (input == MAT_IN_VIEW_DIRECTION) {
        return vec4<f32>(ctx.viewDirection, 0.0);
    }
    if (input == MAT_IN_DEPTH || input == MAT_IN_CAMERA_DISTANCE) {
        return vec4<f32>(ctx.depth);
    }
    if (input == MAT_IN_CURVATURE) {
        return vec4<f32>(ctx.curvature);
    }
    if (input == MAT_IN_CONVEXITY) {
        return vec4<f32>(max(ctx.curvature, 0.0));
    }
    if (input == MAT_IN_CONCAVITY) {
        return vec4<f32>(max(-ctx.curvature, 0.0));
    }
    if (input == MAT_IN_CAVITY) {
        return vec4<f32>(ctx.cavity);
    }
    if (input == MAT_IN_OCCLUSION) {
        return vec4<f32>(ctx.occlusion);
    }
    if (input == MAT_IN_HEIGHT) {
        return vec4<f32>(ctx.height);
    }
    if (input == MAT_IN_NORMAL_VARIANCE) {
        return vec4<f32>(ctx.normalVariance);
    }
    if (input == MAT_IN_TRIPLANAR_WEIGHTS) {
        return vec4<f32>(matTriplanarWeights(ctx.normal, 4.0), 0.0);
    }
    if (input == MAT_IN_MATERIAL_ID) {
        return vec4<f32>(ctx.materialId);
    }
    if (input == MAT_IN_FOOTPRINT) {
        return vec4<f32>(ctx.footprint);
    }
    if (input == MAT_IN_MATERIAL_EMISSION) {
        return ctx.materialEmission;
    }
    if (input == MAT_IN_TILE_GLOW) {
        return ctx.tileGlow;
    }
    if (input == MAT_IN_LANDING_GLOW) {
        return ctx.landingGlow;
    }
    if (input == MAT_IN_KEY_LIGHT_DIRECTION) { // ADR-1967
        return ctx.keyLightDirection;
    }
    if (input == MAT_IN_KEY_LIGHT_COLOR) {
        return ctx.keyLightColor;
    }
    if (input == MAT_IN_SKY_AMBIENT) {
        return ctx.skyAmbient;
    }
    if (input == MAT_IN_WATER_BODY) {
        let cls = floor(max(ctx.instanceEmissive.w, 0.0) / 8192.0); // scene::kTileClassStride
        return vec4<f32>(select(0.0, 1.0, cls < 0.5), select(0.0, 1.0, abs(cls - 1.0) < 0.5),
                         select(0.0, 1.0, abs(cls - 2.0) < 0.5), cls);
    }
    return vec4<f32>(0.0);
}

// A Field op samples the slot at the world position: scalar fields broadcast to all four
// components, vector fields are (x, y, z, 0), colour fields are (rgb, weight). An invalid slot
// reads as zero (fieldTypeOf reports Scalar and fieldScalar returns 0).
fn materialFieldValue(slot: i32, p: vec3<f32>) -> vec4<f32> {
    let kind = fieldTypeOf(slot);
    if (kind == FIELD_TYPE_VECTOR) {
        return vec4<f32>(fieldVector(slot, p), 0.0);
    }
    if (kind == FIELD_TYPE_COLOR) {
        return fieldColor(slot, p);
    }
    return vec4<f32>(fieldScalar(slot, p));
}

// ---- the interpreter ------------------------------------------------------------------------------

fn materialRegisterInRange(r: i32) -> bool {
    return r >= 0 && r < MAT_REGISTERS;
}

// The op record read one field at a time. `let op = ...ops[oi]` instead copies all 112 bytes into
// the live set of every op, and on this backend the live set is what costs: the interpreter's
// dependency chain can only be hidden by occupancy, and occupancy is what a large live set spends.
// Reading through these lets each constant sink into the one branch that wants it, which is worth
// 16% of the interpreter (ADR-050).
fn matOpInput(pi: u32, oi: u32) -> u32 { return materialPrograms.programs[pi].ops[oi].input; }
fn matOpSeed(pi: u32, oi: u32) -> u32 { return materialPrograms.programs[pi].ops[oi].seed; }
fn matOpFieldOrdinal(pi: u32, oi: u32) -> i32 { return materialPrograms.programs[pi].ops[oi].fieldOrdinal; }
fn matOpConstant2(pi: u32, oi: u32) -> vec4<f32> { return materialPrograms.programs[pi].ops[oi].constant2; }
fn matOpConstant3(pi: u32, oi: u32) -> vec4<f32> { return materialPrograms.programs[pi].ops[oi].constant3; }
fn matOpConstant4(pi: u32, oi: u32) -> vec4<f32> { return materialPrograms.programs[pi].ops[oi].constant4; }

// Evaluates one op against the register file; the caller writes the result to register `dst`.
// Takes the op by (program, index) rather than by value: a `let op = ...ops[oi]` copies all 112
// bytes into the live set of every op, and it is that live set, not the loads, that costs --
// the interpreter's register-to-register dependency chain is only hidable by occupancy.
// Reading each field where it is used lets the four constants sink into the five branches
// that want them.
// ADR-1493: one function per op kind, so a compiled program (scene/material_compiler.cpp) calls exactly the code
// the interpreter runs for that op, with its registers passed as values. `k` and `f` are read here, from the buffer,
// so a route that moves an op's constants reaches a compiled program without a recompile.
fn matKInput(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return materialInputValue(matOpInput(pi, oi), ctx);
}

fn matKConstant(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return k;
}

fn matKGradient(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return vec4<f32>(saturate(dot(a.xyz, k.xyz) * f + k.w));
}

fn matKNoise(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return vec4<f32>(fbm3(a.xyz * f + k.xyz, matOpSeed(pi, oi)));
}

fn matKVoronoi(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return vec4<f32>(voronoiF1(a.xyz * f + k.xyz, matOpSeed(pi, oi)));
}

fn matKFresnel(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return vec4<f32>(matPow1(1.0 - saturate(dot(ctx.normal, ctx.viewDirection)), f));
}

fn matKRamp(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return ramp3(k, matOpConstant2(pi, oi), matOpConstant3(pi, oi), a.x);
}

fn matKRemap(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    let inSpan = k.y - k.x;
    var u = vec4<f32>(0.0);
    if (inSpan != 0.0) {
        u = (a - vec4<f32>(k.x)) / inSpan;
    }
    var remapped = u * (k.w - k.z) + vec4<f32>(k.z);
    if (f > 0.5) {
        remapped = clamp(remapped, vec4<f32>(min(k.z, k.w)), vec4<f32>(max(k.z, k.w)));
    }
    return remapped;
}

fn matKMultiply(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return a * b;
}

fn matKAdd(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return a + b;
}

fn matKMix(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return matMix4(a, b, f);
}

fn matKMixby(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return matMix4(a, b, c.x);
}

fn matKPower(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return matPow4(max(a, vec4<f32>(0.0)), f);
}

fn matKSmoothstep(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return matSmoothstep4(k.x, k.y, a);
}

fn matKThreshold(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return select(vec4<f32>(0.0), vec4<f32>(1.0), a >= vec4<f32>(f));
}

fn matKHueshift(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return vec4<f32>(hueShift(a.xyz, f + b.x), a.w);
}

fn matKSaturate(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return vec4<f32>(colorSaturate(a.xyz, f), a.w);
}

fn matKPalette(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return vec4<f32>(cosinePalette(k.xyz, matOpConstant2(pi, oi).xyz, matOpConstant3(pi, oi).xyz,
                                   matOpConstant4(pi, oi).xyz, a.x + f),
                     1.0);
}

fn matKField(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return matFieldGet(fields, matOpFieldOrdinal(pi, oi));
}

// ADR-1642: a texture op's value was sampled by materialTexturePrepass into its slot (4 + k); the loop only reads it.
fn matKTextureTriplanar(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    if (!MAT_PROGRAM_TEXTURES) {
        return vec4<f32>(1.0);
    }
    return matFieldGet(fields, matOpFieldOrdinal(pi, oi));
}

fn matKTextureTriplanarNormal(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    if (!MAT_PROGRAM_TEXTURES) {
        return vec4<f32>(0.0, 0.0, 1.0, 1.0);
    }
    return matFieldGet(fields, matOpFieldOrdinal(pi, oi));
}

fn matKTriplanar(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    let p = a.xyz * f + k.xyz;
    let w = matTriplanarWeights(ctx.normal, matOpConstant2(pi, oi).x);
    let sx = fbm3(vec3<f32>(p.y, p.z, 0.0), matOpSeed(pi, oi));
    let sy = fbm3(vec3<f32>(p.z, p.x, 0.0), matOpSeed(pi, oi));
    let sz = fbm3(vec3<f32>(p.x, p.y, 0.0), matOpSeed(pi, oi));
    return vec4<f32>(w.x * sx + w.y * sy + w.z * sz);
}

fn matKWorldProject(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return vec4<f32>(ctx.worldPosition * f + k.xyz, 1.0);
}

fn matKObjectProject(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return vec4<f32>(ctx.localPosition * f + k.xyz, 1.0);
}

fn matKHeightBlend(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return vec4<f32>(matHeightBlend(a.x, b.x, c.x, f));
}

fn matKDetailNormal(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return vec4<f32>(matReorientNormal(a.xyz, b.xyz), 0.0);
}

fn matKCurvatureMask(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return vec4<f32>(matSmoothstep1(k.x, k.y, ctx.curvature * f));
}

fn matKEdgeWear(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    let edge = saturate(max(ctx.curvature, 0.0) * f);
    let nz = fbm3(ctx.worldPosition * k.x + vec3<f32>(k.y, k.z, k.w), matOpSeed(pi, oi));
    let influence = saturate(matOpConstant2(pi, oi).x);
    let v = edge * (1.0 - influence + influence * nz);
    return vec4<f32>(matSmoothstep1(matOpConstant2(pi, oi).y, matOpConstant2(pi, oi).z, v));
}

fn matKDecalBox(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    let halfExtent = max(abs(matOpConstant2(pi, oi).xyz), vec3<f32>(1e-4));
    let q = (ctx.worldPosition - k.xyz) / halfExtent;
    let soft = saturate(f);
    let mask =
        matDecalFalloff(abs(q.x), soft) * matDecalFalloff(abs(q.y), soft) * matDecalFalloff(abs(q.z), soft);
    return vec4<f32>(q.x * 0.5 + 0.5, q.y * 0.5 + 0.5, mask, mask);
}

fn matKAnisotropy(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    let roughness = max(a.x, 0.0);
    let alpha = roughness * roughness;
    let aniso = clamp(f, -0.95, 0.95);
    let alphaT = alpha * (1.0 + aniso);
    let alphaB = alpha * (1.0 - aniso);
    let n = ctx.normal;
    let tangent = k.xyz - n * dot(n, k.xyz);
    if (dot(tangent, tangent) <= 1e-10) {
        return vec4<f32>(roughness);
    }
    let t = tangent * inverseSqrt(dot(tangent, tangent));
    let viewTangent = ctx.viewDirection - n * dot(n, ctx.viewDirection);
    var cos2 = 0.5;
    if (dot(viewTangent, viewTangent) > 1e-10) {
        let cosine = dot(viewTangent * inverseSqrt(dot(viewTangent, viewTangent)), t);
        cos2 = saturate(cosine * cosine);
    }
    let alphaEff = sqrt(alphaT * alphaT * cos2 + alphaB * alphaB * (1.0 - cos2));
    return vec4<f32>(sqrt(alphaEff));
}

fn matKRoughnessFilter(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    let roughness = max(a.x, 0.0);
    let alpha = roughness * roughness;
    let kernel = min(2.0 * max(f, 0.0) * max(ctx.normalVariance, 0.0), 0.18);
    return vec4<f32>(sqrt(min(alpha + kernel, 1.0)));
}

fn matKMicroDetail(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    let p = a.xyz * f + k.xyz;
    let fade = saturate(1.0 - ctx.footprint * abs(f) * 2.0);
    return vec4<f32>(0.5 + (fbm3(p, matOpSeed(pi, oi)) - 0.5) * fade);
}

fn matKSwizzle(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    // `constant` names the source component of each output channel. The default all-zero
    // constant broadcasts x, which is the case that matters: it takes a value that arrived in
    // some other channel and puts it where every mask op looks for it.
    return vec4<f32>(matPick(a, k.x), matPick(a, k.y), matPick(a, k.z), matPick(a, k.w));
}

fn matKVoronoiEdge(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    // ADR-1069: F2 - F1 is 0 on the boundary between two cells -- polygons, not blobs.
    let w = worleyF1F2(a.xyz * f + k.xyz, matOpSeed(pi, oi));
    return vec4<f32>(w.y - w.x, w.x, w.z, w.y);
}

fn matKQuantize(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    // ADR-1162: the centre of a's square cell, in a's own units, and a uniform random per cell.
    if (!(f > 0.0)) {
        return a;
    }
    let cell = floor(a.xyz * f + k.xyz);
    return vec4<f32>((cell + vec3<f32>(0.5) - k.xyz) / f, hash01(vec3<i32>(cell), matOpSeed(pi, oi)));
}

// ADR-1976: a tile's border that never thins below `value` pixels and is prefiltered under 4 pixels a (sub)tile
// (material_program.hpp TileBorder). Returns (coverage, distance in pixels, (sub)tile size in pixels).
fn matTileBorderAxis(half: f32, local: f32, fw: f32, band: f32, minPixels: f32, sub: f32) -> vec3<f32> {
    let pixel = max(fw, 1e-6);
    let cell = 2.0 * half / sub;
    let h = 0.5 * cell;
    var l = local;
    if (sub > 1.0) {
        l = (local + half) - floor((local + half) / cell) * cell - h;
    }
    let d = h - abs(l);
    let width = max(band, minPixels * fw);
    let t = clamp((d - (width - 0.5 * pixel)) / pixel, 0.0, 1.0);
    let cover = 1.0 - t * t * (3.0 - 2.0 * t);
    let size = cell / pixel;
    let mean = min(2.0 * width / max(cell, 1e-6), 1.0);
    let keep = smoothstep(2.0, 4.0, size);
    return vec3<f32>(mean + (cover - mean) * keep, d / pixel, size);
}

fn matKTileBorder(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let k2 = materialPrograms.programs[pi].ops[oi].constant2;
    let f = materialPrograms.programs[pi].ops[oi].value;
    let sub = max(k2.x, 1.0);
    let bx = matTileBorderAxis(k.x, a.x, ctx.localFootprint.x, k.z, f, sub);
    let bz = matTileBorderAxis(k.y, a.z, ctx.localFootprint.y, k.z, f, sub);
    let top = select(0.0, 1.0, a.y >= k.w - 1e-3);
    return vec4<f32>(1.0 - (1.0 - bx.x) * (1.0 - bz.x), min(bx.y, bz.y), top, min(bx.z, bz.z));
}

// ADR-1970: one side's band, the one-sided twin of matTileBorderAxis (material_program.cpp TileContour).
fn matTileContourSide(half: f32, dist: f32, fw: f32, band: f32, minPixels: f32) -> f32 {
    let pixel = max(fw, 1e-6);
    let width = max(band, minPixels * fw);
    let t = clamp((dist - (width - 0.5 * pixel)) / pixel, 0.0, 1.0);
    let cover = 1.0 - t * t * (3.0 - 2.0 * t);
    let size = 2.0 * half / pixel;
    let mean = min(width / max(2.0 * half, 1e-6), 1.0);
    let e = clamp((size - 2.0) / 2.0, 0.0, 1.0);
    return mean + (cover - mean) * (e * e * (3.0 - 2.0 * e));
}

fn matKTileContour(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    let packedAll = max(b.w, 0.0);
    let classQ = floor(packedAll / 8192.0); // ADR-1965: the water body, above everything (scene::kTileClassStride)
    let packed = packedAll - 8192.0 * classQ;
    let landingQ = floor(packed / 32.0); // ADR-1960: the landing glow in 255ths, above the crest and the mask
    let w = packed - 32.0 * landingQ;
    let landing = clamp(landingQ / 255.0, 0.0, 1.0);
    let mask = u32(floor(w * 0.5));
    let crest = clamp(w - 2.0 * f32(mask), 0.0, 1.0);
    // ADR-1995: each flagged side at its strength (1 - its dimming in 63rds, packed 6 bits a side)
    let sides = max(ctx.tileSides, 0.0);
    let s0 = 1.0 - (sides - 64.0 * floor(sides / 64.0)) / 63.0;
    let s1 = 1.0 - (floor(sides / 64.0) - 64.0 * floor(sides / 4096.0)) / 63.0;
    let s2 = 1.0 - (floor(sides / 4096.0) - 64.0 * floor(sides / 262144.0)) / 63.0;
    let s3 = 1.0 - floor(sides / 262144.0) / 63.0;
    var keep = 1.0;
    if ((mask & 1u) != 0u) { keep = keep * (1.0 - s0 * matTileContourSide(k.x, k.x - a.x, ctx.localFootprint.x, k.z, f)); }
    if ((mask & 2u) != 0u) { keep = keep * (1.0 - s1 * matTileContourSide(k.x, k.x + a.x, ctx.localFootprint.x, k.z, f)); }
    if ((mask & 4u) != 0u) { keep = keep * (1.0 - s2 * matTileContourSide(k.y, k.y - a.z, ctx.localFootprint.y, k.z, f)); }
    if ((mask & 8u) != 0u) { keep = keep * (1.0 - s3 * matTileContourSide(k.y, k.y + a.z, ctx.localFootprint.y, k.z, f)); }
    // ADR-1960: z = the landing outline (all four sides, the contour's band) times the glow; w = the glow
    var ring = 1.0;
    if (landing > 0.0) {
        let lb = select(k.z, k.w, k.w > 0.0); // the landing outline's own band (constant.w), the contour's when 0
        ring = ring * (1.0 - matTileContourSide(k.x, k.x - a.x, ctx.localFootprint.x, lb, f));
        ring = ring * (1.0 - matTileContourSide(k.x, k.x + a.x, ctx.localFootprint.x, lb, f));
        ring = ring * (1.0 - matTileContourSide(k.y, k.y - a.z, ctx.localFootprint.y, lb, f));
        ring = ring * (1.0 - matTileContourSide(k.y, k.y + a.z, ctx.localFootprint.y, lb, f));
    }
    return vec4<f32>(1.0 - keep, crest, (1.0 - ring) * landing, landing);
}

fn matKOklabRamp(pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, fields: MatFields) -> vec4<f32> {
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let f = materialPrograms.programs[pi].ops[oi].value;
    return matOklabRamp4(k, matOpConstant2(pi, oi), matOpConstant3(pi, oi), matOpConstant4(pi, oi), a.x, f < 0.0);
}

// The interpreter: the op's kind read from the buffer, then the kind's function.
fn materialEvalOpKind(kind: u32, pi: u32, oi: u32, ctx: MaterialContext, a: vec4<f32>, b: vec4<f32>, c: vec4<f32>,
                      fields: MatFields) -> vec4<f32> {
    if (kind == MAT_OP_INPUT) {
        return matKInput(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_CONSTANT) {
        return matKConstant(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_GRADIENT) {
        return matKGradient(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_NOISE) {
        return matKNoise(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_VORONOI) {
        return matKVoronoi(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_FRESNEL) {
        return matKFresnel(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_RAMP) {
        return matKRamp(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_REMAP) {
        return matKRemap(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_MULTIPLY) {
        return matKMultiply(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_ADD) {
        return matKAdd(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_MIX) {
        return matKMix(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_MIXBY) {
        return matKMixby(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_POWER) {
        return matKPower(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_SMOOTHSTEP) {
        return matKSmoothstep(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_THRESHOLD) {
        return matKThreshold(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_HUESHIFT) {
        return matKHueshift(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_SATURATE) {
        return matKSaturate(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_PALETTE) {
        return matKPalette(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_FIELD) {
        return matKField(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_TRIPLANAR) {
        return matKTriplanar(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_WORLD_PROJECT) {
        return matKWorldProject(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_OBJECT_PROJECT) {
        return matKObjectProject(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_HEIGHT_BLEND) {
        return matKHeightBlend(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_DETAIL_NORMAL) {
        return matKDetailNormal(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_CURVATURE_MASK) {
        return matKCurvatureMask(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_EDGE_WEAR) {
        return matKEdgeWear(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_DECAL_BOX) {
        return matKDecalBox(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_ANISOTROPY) {
        return matKAnisotropy(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_ROUGHNESS_FILTER) {
        return matKRoughnessFilter(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_MICRO_DETAIL) {
        return matKMicroDetail(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_SWIZZLE) {
        return matKSwizzle(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_VORONOI_EDGE) {
        return matKVoronoiEdge(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_QUANTIZE) {
        return matKQuantize(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_OKLAB_RAMP) {
        return matKOklabRamp(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_TEXTURE_TRIPLANAR) {
        return matKTextureTriplanar(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_TEXTURE_TRIPLANAR_NORMAL) {
        return matKTextureTriplanarNormal(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_TILE_BORDER) {
        return matKTileBorder(pi, oi, ctx, a, b, c, fields);
    }
    if (kind == MAT_OP_TILE_CONTOUR) {
        return matKTileContour(pi, oi, ctx, a, b, c, fields);
    }
    return vec4<f32>(0.0);
}

fn materialEvalOp(pi: u32, oi: u32, ctx: MaterialContext, regs: MatRegs, fields: MatFields) -> vec4<f32> {
    let kind = materialPrograms.programs[pi].ops[oi].kind;
    let reg = materialPrograms.programs[pi].ops[oi].registers;
    return materialEvalOpKind(kind, pi, oi, ctx, matGet(regs, reg.y), matGet(regs, reg.z), matGet(regs, reg.w), fields);
}

// Samples the program's distinct fields once, before any op runs.
//
// This is the single largest thing in the interpreter's cost, and not for the reason it looks
// like. A Field op inlines fields.wgsl's whole evaluator -- combineScalar's four-child loop over
// basicScalar, each of those a grid fetch, a falloff and a noise -- into the *body of the op
// loop*, and the loop body's size is what sets the shader's register allocation and so its
// occupancy. Every material program paid for that, including ones with no Field op and including
// programs of zero ops: measured at 2.2x on an M2 Max. The same evaluator called from outside the
// loop costs nothing measurable.
//
// Hoisting is exact rather than an approximation: a Field op's value is materialFieldValue(slot,
// ctx.worldPosition), and neither argument changes while the program runs. Ops naming the same
// field share an ordinal, so each field is sampled once however often it is read.
fn materialFieldPrepass(pi: u32, p: vec3<f32>) -> MatFields {
    let slots = materialPrograms.programs[pi].fieldSlots;
    var f = matFieldsZero();
    // A loop rather than four calls: one inlined copy of the evaluator is the whole point.
    for (var k = 0; k < i32(MAT_MAX_FIELDS); k = k + 1) {
        let slot = slots[k];
        if (slot >= 0) {
            matFieldSet(&f, k, materialFieldValue(slot, p));
        }
    }
    return f;
}

// ADR-1642: one texture op (scene::textureOpValue is the reference). The including module declares
//   programTexturesSrgb, programTexturesLinear: texture_2d_array<f32>, programTextureSampler: sampler (repeating)
// -- pbr_shade.wgsl at group 2 bindings 9..11. The mip is the one the world footprint asks for: one pixel covers
// `footprint` metres, so footprint x tiles-per-metre x texels-per-tile texels.
fn matTextureSample(linear: bool, layer: i32, uv: vec2<f32>, lod: f32) -> vec4<f32> {
    if (linear) {
        return textureSampleLevel(programTexturesLinear, programTextureSampler, uv, layer, lod);
    }
    return textureSampleLevel(programTexturesSrgb, programTextureSampler, uv, layer, lod);
}

// ADR-1905: one plane's read, its tiling broken when `hex` > 0 (Mikkelsen 2022, "Practical Real-Time Hex-Tiling"):
// the plane is covered by a triangle grid (a vertex every ~0.67 tiles); each vertex reads the image turned by up to
// +-180 x hex degrees and shifted by a hash of the vertex, and the three reads of the fragment's triangle are blended by
// their barycentric weights raised to the 6th (narrow seams). A normal map's x/y are turned back into the plane's frame.
// Returns the colour, or for a normal map its decoded tangent x/y in .xy. `plane` keys the hashes (0..5).
fn matTextureTile(linear: bool, layer: i32, uv: vec2<f32>, lod: f32, isNormal: bool, hex: f32, plane: i32) -> vec4<f32> {
    if (!(hex > 0.0)) {
        let s = matTextureSample(linear, layer, uv, lod);
        if (isNormal) {
            return vec4<f32>(s.xy * 2.0 - 1.0, 0.0, 0.0);
        }
        return s;
    }
    let st = uv * 1.7320508;
    let sk = vec2<f32>(st.x - 0.57735027 * st.y, 1.15470054 * st.y);
    let base = floor(sk);
    let fr = sk - base;
    let z = 1.0 - fr.x - fr.y;
    let s = select(0.0, 1.0, z <= 0.0);
    let s2 = 2.0 * s - 1.0;
    let w = vec3<f32>(-z * s2, s - fr.y * s2, s - fr.x * s2);
    var vs = array<vec2<f32>, 3>(base + vec2<f32>(s, s), base + vec2<f32>(s, 1.0 - s), base + vec2<f32>(1.0 - s, s));
    var acc = vec4<f32>(0.0);
    var wsum = 0.0;
    for (var i = 0; i < 3; i = i + 1) {
        let wi2 = max(w[i], 0.0) * max(w[i], 0.0);
        let wi = wi2 * wi2 * wi2;
        let cell = vec3<i32>(i32(vs[i].x), i32(vs[i].y), plane);
        let angle = hex * (hash01(cell, 1905u) * 6.2831853 - 3.1415927);
        let off = vec2<f32>(hash01(cell, 1906u), hash01(cell, 1907u)) * 7.0;
        let c = cos(angle);
        let sn = sin(angle);
        let r = matTextureSample(linear, layer, vec2<f32>(c * uv.x - sn * uv.y, sn * uv.x + c * uv.y) + off, lod);
        if (isNormal) {
            let t = r.xy * 2.0 - 1.0;
            acc = acc + wi * vec4<f32>(c * t.x + sn * t.y, -sn * t.x + c * t.y, 0.0, 0.0);
        } else {
            acc = acc + wi * r;
        }
        wsum = wsum + wi;
    }
    return acc / max(wsum, 1e-8);
}

fn matTextureOp(pi: u32, oi: u32, ctx: MaterialContext) -> vec4<f32> {
    let isNormal = materialPrograms.programs[pi].ops[oi].kind == MAT_OP_TEXTURE_TRIPLANAR_NORMAL;
    let missing = select(vec4<f32>(1.0), vec4<f32>(0.0, 0.0, 1.0, 1.0), isNormal);
    let layer = materialPrograms.programs[pi].ops[oi].fieldSlot;
    if (layer < 0) {
        return missing;
    }
    let linear = materialPrograms.programs[pi].ops[oi].input == 1u;
    let f = materialPrograms.programs[pi].ops[oi].value;
    let k = materialPrograms.programs[pi].ops[oi].constant;
    let k2 = materialPrograms.programs[pi].ops[oi].constant2;
    let k3 = materialPrograms.programs[pi].ops[oi].constant3; // ADR-1905: (hex, macro, macro scale in tiles (0 = 8), layer)
    let p = ctx.worldPosition * f + k.xyz;
    let n = matSafeNormalize(ctx.normal, vec3<f32>(0.0, 1.0, 0.0));
    let w = matTriplanarWeights(n, k2.x);
    let sg = select(vec3<f32>(-1.0), vec3<f32>(1.0), n >= vec3<f32>(0.0));
    var size = f32(textureDimensions(programTexturesSrgb).x);
    if (linear) {
        size = f32(textureDimensions(programTexturesLinear).x);
    }
    let lod = log2(max(ctx.footprint * abs(f) * size, 1e-6)) + k2.z;
    let green = select(1.0, -1.0, k2.y < 0.0);
    let strength = select(k2.w, 1.0, k2.w == 0.0);
    var colour = vec4<f32>(0.0);
    var perturb = vec3<f32>(0.0);
    for (var i = 0; i < 3; i = i + 1) {
        let wi = w[i];
        if (!(wi >= 1e-3)) {
            continue;
        }
        // the plane's uv, its world tangent (u) and its image-up axis, with u x up the face's outward normal
        var uv = vec2<f32>(-p.z * sg.x, -p.y);
        var tu = vec3<f32>(0.0, 0.0, -sg.x);
        var up = vec3<f32>(0.0, 1.0, 0.0);
        if (i == 1) {
            uv = vec2<f32>(p.x * sg.y, p.z);
            tu = vec3<f32>(sg.y, 0.0, 0.0);
            up = vec3<f32>(0.0, 0.0, -1.0);
        } else if (i == 2) {
            uv = vec2<f32>(p.x * sg.z, -p.y);
            tu = vec3<f32>(sg.z, 0.0, 0.0);
        }
        let s = matTextureTile(linear, layer, uv, lod, isNormal, k3.x, i);
        if (isNormal) {
            let t = s.xy;
            perturb = perturb + wi * strength * (t.x * tu + green * t.y * up);
        } else {
            var cs = s;
            if (k3.w > 0.0) {
                // ADR-1905: a second, 4.3x larger layer of the same image, turned 40 degrees, its own hex hashes
                let ca = 0.76604444;
                let sa = 0.64278761;
                let uv2 = vec2<f32>(ca * uv.x - sa * uv.y, sa * uv.x + ca * uv.y) * 0.23 + vec2<f32>(0.37, 0.61);
                cs = mix(cs, matTextureTile(linear, layer, uv2, lod - 2.1203, false, k3.x, i + 3), 0.4 * k3.w);
            }
            colour = colour + wi * cs;
        }
    }
    if (!isNormal) {
        if (k3.y > 0.0) {
            // ADR-1905: world-space macro variation, in the op's own tile units
            let m = fbm3(p / select(k3.z, 8.0, k3.z <= 0.0), 1905u) * 2.0 - 1.0;
            colour = vec4<f32>(colour.rgb * max(1.0 + 0.8 * k3.y * m, 0.0), colour.a);
        }
        return colour;
    }
    let nw = matSafeNormalize(n + perturb, n);
    let tf = ctx.tangent;
    let bf = ctx.bitangent;
    let det = dot(tf, cross(bf, n));
    if (!(abs(det) > 1e-10)) {
        return vec4<f32>(0.0, 0.0, 1.0, 1.0);
    }
    let ts = vec3<f32>(dot(cross(bf, n), nw), dot(cross(n, tf), nw), dot(cross(tf, bf), nw)) / det;
    return vec4<f32>(matSafeNormalize(ts, vec3<f32>(0.0, 0.0, 1.0)), 1.0);
}

// ADR-1642: samples the program's texture ops once, before any op runs (materialFieldPrepass's reasoning: a texture
// read inlined into the loop body would set every program's register allocation), into slots 4..7.
fn materialTexturePrepass(pi: u32, ctx: MaterialContext, fieldsIn: MatFields) -> MatFields {
    var f = fieldsIn;
    let ops = materialPrograms.programs[pi].textureOps;
    for (var k = 0; k < MAT_MAX_TEXTURE_OPS; k = k + 1) {
        let oi = ops[k];
        if (oi >= 0 && oi < i32(MAT_MAX_OPS)) {
            matFieldSet(&f, 4 + k, matTextureOp(pi, u32(oi), ctx));
        }
    }
    return f;
}

// ---- ADR-3150: a program's relief, marched from above ---------------------------------------------------------------
//
// A terrain's generated ground carries each set's height map in its colour map's alpha and blends rock into ground by
// height (its ops' heightBlend). These functions read the same relief to walk the view ray down into it before the
// program's texture reads, so the program reads every map where the ray met the relief. Only the projection from above
// is marched: that is the one flat and gently sloping ground is drawn with, and the one where relief at a grazing view
// shows. The march fades out as the ground steepens (where the side projections take over) and where its depth spans
// under a pixel. Nothing depends on the frame or on history, so seeking draws what playing draws.

struct MatRelief {
    offset: vec3<f32>,  // the world offset, in the surface's plane, where the program's maps are read (0 = not marched)
    depth: f32,         // metres below the top of the relief where the view ray met it
    scale: f32,         // the fades (distance and steepness) applied to the authored depths; 0 = not marched
    mask: f32,          // the slope mask the blend starts from: cover + (1 - cover) x smoothstep(slope)
    up: f32,            // the sign of the normal's y (which way the top projection faces)
};

// The height (0..1, white high) of one layer's colour op at world position `p`, from the top projection, read exactly as
// the op reads it (its tile, its hex anti-tiling, the footprint's mip). -1 = a flat layer (mid-grey).
fn matReliefLayerHeight(pi: u32, oi: i32, p: vec3<f32>, footprint: f32, up: f32) -> f32 {
    if (oi < 0 || oi >= i32(MAT_MAX_OPS)) {
        return 0.5;
    }
    let o = u32(oi);
    let layer = materialPrograms.programs[pi].ops[o].fieldSlot;
    if (layer < 0) {
        return 1.0; // an unloaded texture reads colour 1
    }
    let linear = materialPrograms.programs[pi].ops[o].input == 1u;
    let f = materialPrograms.programs[pi].ops[o].value;
    let k = materialPrograms.programs[pi].ops[o].constant;
    let k2 = materialPrograms.programs[pi].ops[o].constant2;
    let k3 = materialPrograms.programs[pi].ops[o].constant3;
    let q = p * f + k.xyz;
    var size = f32(textureDimensions(programTexturesSrgb).x);
    if (linear) {
        size = f32(textureDimensions(programTexturesLinear).x);
    }
    let lod = log2(max(footprint * abs(f) * size, 1e-6)) + k2.z;
    return matTextureTile(linear, layer, vec2<f32>(q.x * up, q.z), lod, false, k3.x, 1).a;
}

// Metres below the top of the relief at `p`: each layer's depth below its white, the two blended as the program blends
// its colours.
fn matReliefDepthAt(pi: u32, r: MatRelief, p: vec3<f32>, footprint: f32) -> f32 {
    let ops = materialPrograms.programs[pi].relief;
    let d = materialPrograms.programs[pi].reliefDepth;
    let hg = matReliefLayerHeight(pi, ops.x, p, footprint, r.up);
    let dg = d.x * (1.0 - hg);
    if (ops.z == 0) {
        return dg * r.scale;
    }
    let hr = matReliefLayerHeight(pi, ops.y, p, footprint, r.up);
    let t = matHeightBlend(hg, hr, r.mask, d.w);
    return mix(dg, d.y * (1.0 - hr), t) * r.scale;
}

// The view ray into the relief: `n` the geometric normal facing the camera, `v` towards the eye, `slope` the vertex's
// slope (uv.y), `footprint` metres per pixel (the texture reads' mip), `pixel` a pixel's size across the view (the
// fade: a grazing view stretches the footprint but not how many pixels the relief's depth spans), `steps` the most steps
// (the tier's count).
fn materialReliefMarch(programIndex: i32, worldPos: vec3<f32>, n: vec3<f32>, v: vec3<f32>, slope: f32, footprint: f32,
                       pixel: f32, steps: f32) -> MatRelief {
    var r: MatRelief;
    r.offset = vec3<f32>(0.0);
    r.depth = 0.0;
    r.scale = 0.0;
    r.mask = 0.0;
    r.up = select(-1.0, 1.0, n.y >= 0.0);
    if (programIndex < 0 || programIndex >= MAT_MAX_PROGRAMS || u32(programIndex) >= materialPrograms.count) {
        return r;
    }
    let pi = u32(programIndex);
    if (materialPrograms.programs[pi].relief.w == 0) {
        return r;
    }
    let d = materialPrograms.programs[pi].reliefDepth;
    let s = materialPrograms.programs[pi].reliefSlope;
    let deepest = max(d.x, d.y);
    // The two fades: the depth's span on screen (full from 6 pixels, none under 2: a model's march runs down to a third of
    // a pixel, but a terrain's reaches to the horizon and its few centimetres read as relief only near the camera), and
    // the top projection's share of the triplanar blend.
    let w = matTriplanarWeights(n, 4.0);
    r.scale = smoothstep(2.0, 6.0, deepest / max(pixel, 1e-7)) * smoothstep(0.6, 0.9, w.y);
    r.mask = d.z + (1.0 - d.z) * smoothstep(s.x, s.y, slope);
    let nv = dot(n, v);
    if (r.scale <= 0.0 || nv <= 0.0 || steps < 0.5) {
        r.scale = 0.0;
        return r;
    }
    let total = deepest * r.scale;
    // The ray's slide along the surface per metre of depth, limited at grazing views (as ADR-3147's march).
    let lateral = -(v - n * nv) / max(nv, 0.25);
    // Fewer steps as the fade thins the relief: a step's share of a faded depth would be finer than it needs to be.
    let stepsTaken = clamp(floor(mix(steps, max(steps * 0.25, 4.0), nv) * mix(0.5, 1.0, r.scale) + 0.5), 4.0, 64.0);
    let count = u32(stepsTaken);
    let stepDepth = total / stepsTaken;
    var prevDepth = 0.0;
    var prevGap = matReliefDepthAt(pi, r, worldPos, footprint); // > 0 while the ray is above the relief
    var hit = 0.0;
    if (prevGap > 0.0) {
        hit = total;
        for (var i = 1u; i <= count; i = i + 1u) {
            let rayDepth = stepDepth * f32(i);
            let gap = matReliefDepthAt(pi, r, worldPos + lateral * rayDepth, footprint) - rayDepth;
            if (gap <= 0.0) {
                hit = mix(prevDepth, rayDepth, prevGap / max(prevGap - gap, 1e-9));
                break;
            }
            prevDepth = rayDepth;
            prevGap = gap;
        }
    }
    r.offset = lateral * hit;
    r.depth = hit;
    return r;
}

// How much of a directional light (`toLight`, unit) the relief blocks where the view ray met it, 0..1: ADR-3147's climb.
fn materialReliefShadow(programIndex: i32, r: MatRelief, worldPos: vec3<f32>, n: vec3<f32>, toLight: vec3<f32>,
                        footprint: f32, steps: f32) -> f32 {
    if (steps < 0.5 || r.scale <= 0.0 || programIndex < 0 || programIndex >= MAT_MAX_PROGRAMS ||
        u32(programIndex) >= materialPrograms.count) {
        return 0.0;
    }
    let pi = u32(programIndex);
    let d = materialPrograms.programs[pi].reliefDepth;
    let total = max(d.x, d.y) * r.scale;
    if (r.depth <= total * 0.01) {
        return 0.0;
    }
    let nl = dot(n, toLight);
    if (nl <= 0.0) {
        return 0.0;
    }
    let lateral = (toLight - n * nl) / max(nl, 0.1);
    let count = clamp(u32(steps * mix(0.5, 1.0, r.scale) + 0.5), 2u, 32u);
    let stepRise = r.depth / f32(count);
    let softness = 1.0 / (total * 0.08);
    let start = worldPos + r.offset;
    var blocked = 0.0;
    for (var i = 1u; i < count; i = i + 1u) {
        let rise = stepRise * f32(i);
        let above = (r.depth - rise) - matReliefDepthAt(pi, r, start + lateral * rise, footprint) - total * 0.02;
        blocked = max(blocked, clamp(above * softness, 0.0, 1.0) * (1.0 - f32(i) / f32(count)));
    }
    return blocked;
}

// Runs ops [first, first + count) of program `pi` over `regs`.
fn materialRunOps(pi: u32, first: u32, count: u32, ctx: MaterialContext, regsIn: MatRegs,
                  fields: MatFields) -> MatRegs {
    var regs = regsIn;
    for (var i = 0u; i < MAT_MAX_OPS; i = i + 1u) {
        if (i >= count) {
            break;
        }
        let index = first + i;
        if (index >= MAT_MAX_OPS) {
            break;
        }
        let reg = materialPrograms.programs[pi].ops[index].registers;
        let dst = reg.x;
        if (!materialRegisterInRange(dst) || !materialRegisterInRange(reg.y) ||
            !materialRegisterInRange(reg.z) || !materialRegisterInRange(reg.w)) {
            continue;
        }
        matSet(&regs, dst, materialEvalOp(pi, index, ctx, regs, fields));
    }
    return regs;
}

// ADR-904: the program's emission facts (MaterialProgramGpu.flags.x), 0 for no program -- the caller
// asks this only where `materialProgramAdmits` let the program run.
fn materialProgramFlags(programIndex: i32) -> i32 {
    if (programIndex < 0 || programIndex >= MAT_MAX_PROGRAMS || u32(programIndex) >= materialPrograms.count) {
        return 0;
    }
    return materialPrograms.programs[u32(programIndex)].flags.x;
}

// Evaluates the program in slot `programIndex` for `ctx`, starting from the material's own values
// in `base`. A programIndex outside 0..count-1 returns `base` unchanged.
// Whether program `programIndex` runs on this fragment at all (scene::MaterialGate). Header lanes:
// opacityCountPad.w = the tested instanceRandom component + 1 (0 = no instance test);
// emissionIntensityPad = (intensity, below, near, far), near/far 0 = no edge. A fragment the gate
// refuses takes the program-less path, so the caller asks this BEFORE deciding which path it is
// on -- see pbr_shade.wgsl.
fn materialProgramAdmits(programIndex: i32, instanceRandom: vec4<f32>, cameraDistance: f32) -> bool {
    if (programIndex < 0 || programIndex >= MAT_MAX_PROGRAMS || u32(programIndex) >= materialPrograms.count) {
        return true; // not a gate's business: evaluateMaterialProgram answers an unknown index itself
    }
    let pi = u32(programIndex);
    let lane = materialPrograms.programs[pi].opacityCountPad.w;
    let g = materialPrograms.programs[pi].emissionIntensityPad;
    if (lane > 0 && !(instanceRandom[u32(min(lane, 4)) - 1u] < g.y)) {
        return false;
    }
    return cameraDistance >= g.z && (g.w <= 0.0 || cameraDistance < g.w);
}

fn evaluateMaterialProgram(programIndex: i32, ctx: MaterialContext, base: MaterialResult) -> MaterialResult {
    if (programIndex < 0 || programIndex >= MAT_MAX_PROGRAMS || u32(programIndex) >= materialPrograms.count) {
        return base;
    }
    let pi = u32(programIndex);
    var regs = matRegsZero();
    var local = ctx;
    var fields = materialFieldPrepass(pi, ctx.worldPosition);
    if (MAT_PROGRAM_TEXTURES) { // ADR-1642: compiled out of every pipeline that does not ask for it
        fields = materialTexturePrepass(pi, ctx, fields);
    }
    let baseCount = u32(max(materialPrograms.programs[pi].opacityCountPad.y, 0));
    var result = base;

    // ADR-1561: the base's ops and each layer's (ADR-036) run through one call of materialRunOps -- segment 0 is the
    // base, segment 1 + li layer li -- so the interpreter's op dispatch is compiled once per shader, not twice. The
    // arithmetic and its order are what the base-then-layer-loop form did.
    let layerCount = u32(max(materialPrograms.programs[pi].opacityCountPad.z, 0));
    let segments = 1u + min(layerCount, MAT_MAX_LAYERS);
    for (var seg = 0u; seg < segments; seg = seg + 1u) {
        var first = 0u;
        var count = baseCount;
        if (seg > 0u) {
            let range = materialPrograms.programs[pi].layers[seg - 1u].range;
            local.height = result.height;
            first = u32(max(range.x, 0));
            count = u32(max(range.y, 0));
        }
        regs = materialRunOps(pi, first, count, local, regs, fields);
        if (seg == 0u) {
            let outputs = materialPrograms.programs[pi].outputs;
            let opacityRegister = materialPrograms.programs[pi].opacityCountPad.x;
            let aux = materialPrograms.programs[pi].aux;
            if (materialRegisterInRange(outputs.x)) {
                result.baseColor = max(matGet(regs, outputs.x).xyz, vec3<f32>(0.0));
            }
            if (materialRegisterInRange(outputs.y)) {
                result.metallic = saturate(matGet(regs, outputs.y).x);
            }
            if (materialRegisterInRange(outputs.z)) {
                result.roughness = saturate(matGet(regs, outputs.z).x);
            }
            if (materialRegisterInRange(outputs.w)) {
                result.emission = matGet(regs, outputs.w).xyz * materialPrograms.programs[pi].emissionIntensityPad.x;
            }
            if (materialRegisterInRange(opacityRegister)) {
                result.opacity = saturate(matGet(regs, opacityRegister).x);
            }
            if (materialRegisterInRange(aux.x)) {
                result.normal = matSafeNormalize(matGet(regs, aux.x).xyz, vec3<f32>(0.0, 0.0, 1.0));
            }
            if (materialRegisterInRange(aux.y)) {
                result.occlusion = saturate(matGet(regs, aux.y).x);
            }
            if (materialRegisterInRange(aux.z)) {
                result.height = matGet(regs, aux.z).x;
            }
            continue;
        }
        // ---- layer seg - 1 (ADR-036) ----
        let layer = materialPrograms.programs[pi].layers[seg - 1u];
        var mask = 1.0;
        if (materialRegisterInRange(layer.aux.z)) {
            mask = saturate(matGet(regs, layer.aux.z).x);
        }
        var layerHeight = 0.0;
        if (materialRegisterInRange(layer.aux.w)) {
            layerHeight = matGet(regs, layer.aux.w).x;
        }
        let t = matHeightBlend(result.height, layerHeight, mask, layer.params.y);
        if (materialRegisterInRange(layer.outputs.x)) {
            result.baseColor = mix(result.baseColor, max(matGet(regs, layer.outputs.x).xyz, vec3<f32>(0.0)), t);
        }
        if (materialRegisterInRange(layer.outputs.y)) {
            result.metallic = mix(result.metallic, saturate(matGet(regs, layer.outputs.y).x), t);
        }
        if (materialRegisterInRange(layer.outputs.z)) {
            result.roughness = mix(result.roughness, saturate(matGet(regs, layer.outputs.z).x), t);
        }
        if (materialRegisterInRange(layer.outputs.w)) {
            result.emission = mix(result.emission, matGet(regs, layer.outputs.w).xyz * layer.params.x, t);
        }
        if (materialRegisterInRange(layer.aux.x)) {
            let value = matSafeNormalize(matGet(regs, layer.aux.x).xyz, vec3<f32>(0.0, 0.0, 1.0));
            result.normal = matSafeNormalize(mix(result.normal, value, t), vec3<f32>(0.0, 0.0, 1.0));
        }
        if (materialRegisterInRange(layer.aux.y)) {
            result.occlusion = mix(result.occlusion, saturate(matGet(regs, layer.aux.y).x), t);
        }
        result.height = mix(result.height, layerHeight, t);
    }
    return result;
}

// ADR-1493: the entry the shading passes call. In the source tree it is the interpreter. A pipeline variant built for
// a scene's programs (ProceduralRenderer, scene/material_compiler.cpp) replaces everything between the two markers
// with one straight-line function per program and a switch on the slot that falls back to the interpreter.
// @@material-compiled-begin
fn evaluateMaterialProgramFast(programIndex: i32, ctx: MaterialContext, base: MaterialResult) -> MaterialResult {
    return evaluateMaterialProgram(programIndex, ctx, base);
}
// @@material-compiled-end
