// The specks a contact throws (ADR-3238). Where each one is follows from its burst's seed and age alone: nothing is
// simulated or kept, so any frame is drawn the same however it was reached.

#include "common.wgsl"

struct Burst {
    at: vec3<f32>,
    age: f32,
    normal: vec3<f32>,
    ageBefore: f32,
    along: vec3<f32>,
    life: f32,
    color: vec3<f32>,
    glow: f32,
    size: f32,
    speed: f32,
    spread: f32,
    fall: f32,
    seed: u32,
    wide: f32,
    lies: u32,
    unused2: u32,
};

@group(1) @binding(0) var<storage, read> bursts: array<Burst>;

const kPerBurst: u32 = 256u; // rendering/contact_answers.cpp

struct SpeckOut {
    @builtin(position) clip: vec4<f32>,
    @location(0) offset: vec2<f32>,
    @location(1) world: vec3<f32>,
    @location(2) prevClip: vec4<f32>,
    @location(3) @interpolate(flat) color: vec4<f32>, // radiance, coverage
    @location(4) @interpolate(flat) glow: f32,        // of it, what is its own light
};

fn speckRandom(seed: u32, k: u32) -> f32 {
    var h = seed ^ (k * 0x9E3779B1u);
    h = (h ^ (h >> 16u)) * 0x85EBCA6Bu;
    h = (h ^ (h >> 13u)) * 0xC2B2AE35u;
    return f32((h ^ (h >> 16u)) >> 8u) / 16777216.0;
}

fn speckAt(b: Burst, seed: u32, age: f32) -> vec3<f32> {
    let n = b.normal;
    let across = normalize(cross(n, select(vec3<f32>(1.0, 0.0, 0.0), vec3<f32>(0.0, 0.0, 1.0), abs(n.x) > 0.7)));
    let other = cross(n, across);
    let turn = speckRandom(seed, 1u) * 2.0 * PI;
    let lean = b.spread * sqrt(speckRandom(seed, 2u)) * 0.5 * PI;
    let way = n * cos(lean) + (across * cos(turn) + other * sin(turn)) * sin(lean) + b.along * 0.25;
    let v = way * b.speed * mix(0.35, 1.0, speckRandom(seed, 3u));
    // Air slows what is light; a stone's weight pulls it down.
    let drag = mix(2.6, 0.6, clamp(b.fall, 0.0, 1.0));
    let slowed = (1.0 - exp(-drag * age)) / drag;
    let g = vec3<f32>(0.0, -9.81 * b.fall, 0.0);
    var p = v * slowed + g * ((age - slowed) / drag);
    // What hardly falls drifts.
    let drift = (1.0 - clamp(abs(b.fall) * 4.0, 0.0, 1.0)) * 0.22 * min(age, 2.0);
    let phase = speckRandom(seed, 4u) * 2.0 * PI;
    p = p + vec3<f32>(sin(age * 1.1 + phase), 0.35 * sin(age * 0.8 + 2.0 * phase), cos(age * 0.9 + 1.7 * phase)) * drift;
    // And nothing goes into the ground.
    if (b.lies != 0u) {
        let under = dot(p, n);
        p = p - n * min(under - 0.5 * b.size, 0.0);
    }
    let start = vec3<f32>(speckRandom(seed, 7u), speckRandom(seed, 8u), speckRandom(seed, 9u)) * 2.0 - 1.0;
    return b.at + p + start * b.wide;
}

@vertex
fn vs_speck(@builtin(vertex_index) corner: u32, @builtin(instance_index) index: u32) -> SpeckOut {
    let b = bursts[index / kPerBurst];
    let seed = ((b.seed + (index % kPerBurst)) * 0x9E3779B1u) ^ b.seed;
    let lives = b.life * mix(0.55, 1.0, speckRandom(seed, 5u));
    let part = clamp(b.age / lives, 0.0, 1.0);
    let centre = speckAt(b, seed, b.age);
    let before = speckAt(b, seed, b.ageBefore);
    var half = 0.5 * b.size * mix(0.5, 1.7, pow(speckRandom(seed, 6u), 2.5)) * smoothstep(0.0, 0.04, part);
    var coverage = (1.0 - smoothstep(0.55, 1.0, part)) * select(1.0, 0.0, b.age >= lives);
    // Never thinner than a pixel and a half: further off it fades instead of flickering.
    let depth = max(dot(centre - frame.cameraPos.xyz, frame.cameraForward.xyz), 1e-3);
    let pixel = 2.0 * depth * frame.cameraUp.w * frame.targetSize.w;
    let least = 0.75 * pixel;
    if (half < least) {
        coverage = coverage * (half * half) / (least * least);
        half = least;
    }
    coverage = coverage * smoothstep(0.15, 0.6, depth); // not a disc over the lens
    let side = vec2<f32>(select(-1.0, 1.0, (corner & 1u) != 0u), select(-1.0, 1.0, (corner & 2u) != 0u));
    let offset = (frame.cameraRight.xyz * side.x + frame.cameraUp.xyz * side.y) * half;
    let world = centre + offset;
    var light = frame.skyParams.rgb + vec3<f32>(0.25 * frame.params.w);
    for (var i = 0u; i < min(u32(frame.envParams.z), MAX_LIGHTS); i = i + 1u) {
        if (frame.lights[i].positionType.w < 0.5) {
            light = light + frame.lights[i].colorIntensity.rgb * 0.25;
        }
    }
    var out: SpeckOut;
    out.clip = frame.viewProj * vec4<f32>(world, 1.0);
    if (coverage <= 0.0) {
        out.clip = vec4<f32>(0.0, 0.0, -1.0, 1.0);
    }
    out.prevClip = frame.prevViewProj * vec4<f32>(before + offset, 1.0);
    out.offset = side;
    out.world = world;
    let own = b.color * b.glow * mix(0.35, 1.0, speckRandom(seed, 10u)); // some near, some deep in the cloud
    let lit = b.color * light;
    out.color = vec4<f32>(own + lit, coverage);
    out.glow = b.glow;
    return out;
}

struct SpeckTargets {
    @location(0) color: vec4<f32>,
    @location(1) normalRoughness: vec4<f32>,
    @location(2) velocity: vec4<f32>,
    @location(3) emission: vec4<f32>,
    @location(4) ids: u32,
};

@fragment
fn fs_speck(in: SpeckOut) -> SpeckTargets {
    let d = length(in.offset);
    if (d >= 1.0) {
        discard;
    }
    let covered = in.color.a * (1.0 - smoothstep(0.35, 1.0, d));
    let seen = applyFog(in.color.rgb, in.world);
    var out: SpeckTargets;
    out.color = vec4<f32>(seen * covered, covered);
    out.normalRoughness = vec4<f32>(0.0);
    out.velocity = vec4<f32>(screenVelocityAt(in.clip, in.prevClip), 0.0, covered);
    out.emission = vec4<f32>(select(vec3<f32>(0.0), seen, in.glow > 0.0) * covered, covered * min(in.glow, 1.0));
    out.ids = 0u;
    return out;
}
