// The contact map (ADR-3235): what bodies press aside, seen from above, for the plants' vertex stages to read
// (common.wgsl `contactPush`). One square for each press, shaded by the same arithmetic as `contact::pushAt`
// (src/contact/press.cpp); the target keeps the largest of what is drawn on it, so their order cannot matter.
//
// r = towards +x, g = towards -x, b = towards +z, a = towards -z.

struct ContactMapView {
    centre: vec2<f32>,   // world xz, on a whole texel
    toClip: f32,         // 2 / the metres the map is across
    unused: f32,
};

struct Press {
    at: vec2<f32>,
    along: vec2<f32>,
    radius: f32,
    amount: f32,
    unused: vec2<f32>,
};

@group(0) @binding(0) var<uniform> view: ContactMapView;
@group(0) @binding(1) var<storage, read> presses: array<Press>;

struct PressOut {
    @builtin(position) clip: vec4<f32>,
    @location(0) offset: vec2<f32>, // metres from the middle
    @location(1) @interpolate(flat) index: u32,
};

@vertex
fn vs_press(@builtin(vertex_index) corner: u32, @builtin(instance_index) index: u32) -> PressOut {
    let p = presses[index];
    let side = vec2<f32>(select(-1.0, 1.0, (corner & 1u) != 0u), select(-1.0, 1.0, (corner & 2u) != 0u));
    var out: PressOut;
    out.offset = side * p.radius;
    let at = (p.at - view.centre + out.offset) * view.toClip;
    out.clip = vec4<f32>(at.x, -at.y, 0.0, 1.0); // z grows down the texture
    out.index = index;
    return out;
}

@fragment
fn fs_press(in: PressOut) -> @location(0) vec4<f32> {
    let p = presses[in.index];
    let away = length(in.offset);
    let d = away / p.radius;
    if (d >= 1.0) {
        discard;
    }
    let fall = 1.0 - smoothstep(0.55, 1.0, d);
    let way = in.offset / max(away, 0.15 * p.radius) + p.along;
    let push = way / max(1.0, length(way)) * (fall * p.amount);
    return vec4<f32>(push.x, -push.x, push.y, -push.y);
}
