// ADR-3459: the projection's opening over the scene, for the outputs that are given a picture and not a window (Syphon,
// NDI, the project's own outputs): the scene as far as it has come, and the logo's box on top.

struct Opening {
    box: vec4<i32>,     // x, y, width, height of the logo's box; width 0 is no logo
    shown: vec4<f32>,   // x: how much of the scene shows
};

@group(0) @binding(0) var scene: texture_2d<f32>;
@group(0) @binding(1) var logo: texture_2d<f32>;
@group(0) @binding(2) var<uniform> opening: Opening;

@vertex
fn vs_main(@builtin(vertex_index) index: u32) -> @builtin(position) vec4<f32> {
    var positions = array<vec2<f32>, 3>(vec2<f32>(-1.0, -1.0), vec2<f32>(3.0, -1.0), vec2<f32>(-1.0, 3.0));
    return vec4<f32>(positions[index], 0.0, 1.0);
}

@fragment
fn fs_main(@builtin(position) at: vec4<f32>) -> @location(0) vec4<f32> {
    let p = vec2<i32>(at.xy);
    var colour = textureLoad(scene, p, 0).rgb * opening.shown.x;
    let q = p - opening.box.xy;
    if (all(q >= vec2<i32>(0)) && all(q < opening.box.zw)) {
        colour = colour + textureLoad(logo, q, 0).rgb;
    }
    return vec4<f32>(min(colour, vec3<f32>(1.0)), 1.0);
}
