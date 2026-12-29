// The spray a falls throws up where it lands (ADR-3199): drops on ballistic paths and a low mist, drawn over the water.
//
// Every drop is a function of the timeline second alone -- its number and which of its lives it is in seed it, its age
// places it -- so there is nothing to simulate, a seek lands on the frame play reaches, and a render matches both.
//
// Group 0 is the frame's; group 1 is this pass's: the feet of the falls (water.wgsl reads the same buffer) .
#include "common.wgsl"
const kCloseCasters: bool = false;
#include "shadows.wgsl"

struct WaterPlunges {
    head: vec4<f32>,                  // x = how many, y = the timeline second, z = 1 when the scene's depth is bound
    feet: array<vec4<f32>, 48>,       // three each: center.xyz, halfWidth; outward.xy, drop, amount; color.rgb, 0
};
@group(1) @binding(0) var<uniform> plunges: WaterPlunges;

const kDrops: u32 = 560u;     // of each foot's instances, this many are drops...
const kMist: u32 = 80u;       // ...and this many mist
const kGravity: f32 = 9.81;

struct SprayOut {
    @builtin(position) clip: vec4<f32>,
    @location(0) at: vec2<f32>,       // -1..1 over the quad
    @location(1) @interpolate(flat) color: vec4<f32>, // foam colour, opacity
    @location(2) worldPos: vec3<f32>,
    @location(3) @interpolate(flat) mist: f32,
};

fn sprayHashU(x: u32) -> u32 {
    var h = x * 0x9E3779B1u;
    h = (h ^ (h >> 16u)) * 0x85EBCA6Bu;
    h = (h ^ (h >> 13u)) * 0xC2B2AE35u;
    return h ^ (h >> 16u);
}

fn spray01(seed: u32, k: u32) -> f32 {
    return f32(sprayHashU(seed ^ (k * 0x27D4EB2Fu)) >> 8u) / 16777216.0;
}

@vertex
fn vs_spray(@builtin(vertex_index) vertex: u32, @builtin(instance_index) instance: u32) -> SprayOut {
    var out: SprayOut;
    let per = kDrops + kMist;
    let foot = instance / per;
    let i = instance % per;
    let a = plunges.feet[foot * 3u];
    let b = plunges.feet[foot * 3u + 1u];
    let c = plunges.feet[foot * 3u + 2u];
    let outward = vec3<f32>(b.x, 0.0, b.y);
    let across = vec3<f32>(-b.y, 0.0, b.x);
    let drop = b.z;
    let t = plunges.head.y;
    let mist = i >= kDrops;
    let id = sprayHashU(instance + 1u);
    let corner = vec2<f32>(select(-1.0, 1.0, (vertex & 1u) == 1u), select(-1.0, 1.0, vertex >= 2u));

    // How long this one lives is its own and never changes, so which life it is in is a floor of the clock.
    let kick = sqrt(max(drop, 0.05));
    let rise = mix(0.03, 0.42, spray01(id, 1u) * spray01(id, 2u)) * kick; // metres it climbs, most of them little
    let up = sqrt(2.0 * kGravity * rise);
    var life = 2.0 * up / kGravity;
    if (mist) {
        life = mix(1.6, 3.2, spray01(id, 1u));
    }
    let turn = t / life + spray01(id, 3u);
    let cycle = floor(turn);
    let age = turn - cycle;
    let seed = sprayHashU(id ^ (u32(i32(cycle)) * 0x9E3779B1u));
    let u = spray01(seed, 1u) * 2.0 - 1.0;
    let s = age * life;

    var center = a.xyz + across * (u * a.w);
    var radius = 0.0;
    var opacity = 0.0;
    var axisX = frame.cameraRight.xyz;
    var axisY = frame.cameraUp.xyz;
    let viewDepth0 = max(dot(center - frame.cameraPos.xyz, frame.cameraForward.xyz), 0.05);
    let pixel = 2.0 * viewDepth0 * frame.cameraUp.w * frame.targetSize.w; // metres one pixel covers there
    if (mist) {
        let throwOut = mix(0.05, 0.4, spray01(seed, 2u)) * kick;
        center = center + outward * (throwOut * (0.25 + age)) + across * ((spray01(seed, 3u) - 0.5) * 0.3 * age * kick) +
                 vec3<f32>(0.0, (0.04 + 0.34 * age * spray01(seed, 4u)) * kick, 0.0);
        radius = mix(0.12, 0.32, spray01(seed, 5u)) * kick * (0.6 + 0.7 * age);
        opacity = 0.085 * smoothstep(0.0, 0.25, age) * (1.0 - age) * (1.0 - age) * 1.7;
    } else {
        // Outward mostly, a little back at the rock, fanned to the sides.
        let speed = mix(-0.25, 1.1, spray01(seed, 2u)) * kick;
        let fan = (spray01(seed, 3u) - 0.5) * 0.9 * kick;
        let v = outward * speed + across * fan;
        center = center + v * s + vec3<f32>(0.0, up * s - 0.5 * kGravity * s * s, 0.0);
        let velocity = v + vec3<f32>(0.0, up - kGravity * s, 0.0);
        radius = mix(0.0014, 0.0055, spray01(seed, 4u) * spray01(seed, 5u)) * sqrt(kick);
        // A drop is drawn out along its path over a sixtieth of a second, as a frame of film draws it.
        let flat2 = vec2<f32>(dot(velocity, axisX), dot(velocity, axisY));
        let pace = length(flat2);
        let along = select(vec2<f32>(0.0, 1.0), flat2 / max(pace, 1e-4), pace > 1e-4);
        let right = axisX;
        let upward = axisY;
        // Thinner than a pixel, it is drawn a pixel wide and as much fainter: it dims with distance, it never flickers.
        let drawn = max(radius, 0.6 * pixel);
        opacity = 0.7 * min(radius / drawn, 1.0) * smoothstep(0.0, 0.06, age) * (1.0 - smoothstep(0.9, 1.0, age));
        axisY = (right * along.x + upward * along.y) * (1.0 + pace / 100.0 / drawn);
        axisX = right * along.y - upward * along.x;
        radius = drawn;
    }
    let world = center + (axisX * corner.x + axisY * corner.y) * radius;
    out.worldPos = world;
    out.at = corner;
    out.color = vec4<f32>(c.rgb, opacity * clamp(b.w, 0.0, 4.0));
    out.mist = select(0.0, 1.0, mist);
    out.clip = frame.viewProj * vec4<f32>(world, 1.0);
    if (out.color.w <= 0.0005) {
        out.clip = vec4<f32>(2.0, 2.0, 2.0, 1.0); // spent: off the frame
    }
    return out;
}

@fragment
fn fs_spray(in: SprayOut) -> SceneOut {
    let r = dot(in.at, in.at);
    // Soft edges for the mist, a firmer one for a drop.
    var cover = (1.0 - r) * (1.0 - r);
    if (in.mist < 0.5) {
        cover = 1.0 - smoothstep(0.35, 1.0, r);
    }
    if (r >= 1.0) {
        cover = 0.0;
    }
    if (in.mist > 0.5 && plunges.head.z > 0.5) {
        // The mist ends softly against the rock and the bed instead of being cut by them.
        let size = vec2<i32>(textureDimensions(sceneLinearDepth, 0));
        let behind = textureLoad(sceneLinearDepth, clamp(vec2<i32>(in.clip.xy), vec2<i32>(0), size - vec2<i32>(1)), 0).r;
        let here = dot(in.worldPos - frame.cameraPos.xyz, frame.cameraForward.xyz);
        cover = cover * smoothstep(0.0, 0.2, behind - here);
    }
    var out: SceneOut;
    out.color = vec4<f32>(applyFog(in.color.rgb, in.worldPos), clamp(in.color.w * cover, 0.0, 1.0));
    out.normalRoughness = vec4<f32>(0.0);
    out.velocity = vec2<f32>(0.0);
    out.emission = vec4<f32>(0.0);
    out.ids = 0u;
    return out;
}
