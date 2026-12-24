// The glow map (ADR-3238): where the ground lights up from being touched, seen from above, for every lit surface to
// read (common.wgsl `contactGlow`). One square for each glow and layer; the target keeps the brightest, so their order
// cannot matter and steps on one spot do not add up to white.
//
// rgb = radiance, a = the height it lies at, above the camera.

struct Glow {
    at: vec3<f32>, // xz from the layer's middle, y from the camera
    radius: f32,
    radiance: vec3<f32>,
    toClip: f32,   // 2 / the metres its layer is across
};

@group(0) @binding(0) var<storage, read> glows: array<Glow>;

struct GlowOut {
    @builtin(position) clip: vec4<f32>,
    @location(0) offset: vec2<f32>, // -1..1
    @location(1) @interpolate(flat) index: u32,
};

@vertex
fn vs_glow(@builtin(vertex_index) corner: u32, @builtin(instance_index) index: u32) -> GlowOut {
    let g = glows[index];
    let side = vec2<f32>(select(-1.0, 1.0, (corner & 1u) != 0u), select(-1.0, 1.0, (corner & 2u) != 0u));
    let at = (g.at.xz + side * g.radius) * g.toClip;
    var out: GlowOut;
    out.clip = vec4<f32>(at.x, -at.y, 0.0, 1.0);
    out.offset = side;
    out.index = index;
    return out;
}

@fragment
fn fs_glow(in: GlowOut) -> @location(0) vec4<f32> {
    let d2 = dot(in.offset, in.offset);
    if (d2 >= 1.0) {
        discard;
    }
    let g = glows[in.index];
    let fall = (1.0 - d2) * (1.0 - d2);
    return vec4<f32>(g.radiance * fall, g.at.y);
}
