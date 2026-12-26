// The mark maps (ADR-3247): what contacts have left in the ground, seen from above, for every lit surface to read
// (common.wgsl `contactMark`). One square for each mark and layer. The targets keep the most of each channel, so the order
// marks are drawn in cannot matter and steps on one spot do not add up.
//
// Target 0: r = metres pressed in, g = metres pushed up round it, b = how wet, a = the height the ground has there, above
// the camera. Target 1: the stain's colour times how much of it there is, and how much.

struct Mark {
    at: vec4<f32>,     // xz from the map's middle, y from the camera; w = the shape
    along: vec4<f32>,  // xy = the way it lies, zw = half its length and width, metres
    amount: vec4<f32>, // depth, rim, wet, a number of its own
    stain: vec4<f32>,  // rgb, and how much
    slope: vec4<f32>,  // xy = how the ground climbs along x and z
};
struct Layer {
    toClip: f32, // 2 / the metres it is across
    texel: f32,  // metres
    middle: vec2<f32>, // the map's, world xz
};

@group(0) @binding(0) var<storage, read> marks: array<Mark>;
@group(0) @binding(1) var<uniform> layer: Layer;

struct MarkOut {
    @builtin(position) clip: vec4<f32>,
    @location(0) at: vec2<f32>,    // metres from its middle, along and across it
    @location(1) place: vec2<f32>, // metres from its middle, xz
    @location(2) @interpolate(flat) index: u32,
};

const kFoot = 0.0;
const kHoof = 1.0;
const kRound = 2.0;
const kWorn = 4.0;

// Half as big as it is drawn: one finer than the map spreads over a texel or two, and is shallower for it.
fn drawnHalf(half: vec2<f32>) -> vec2<f32> { return max(half, vec2<f32>(0.75 * layer.texel)); }
fn edgeOf(half: vec2<f32>) -> f32 { return max(0.32 * min(half.x, half.y), 1.2 * layer.texel); }

@vertex
fn vs_mark(@builtin(vertex_index) corner: u32, @builtin(instance_index) index: u32) -> MarkOut {
    let m = marks[index];
    let side = vec2<f32>(select(-1.0, 1.0, (corner & 1u) != 0u), select(-1.0, 1.0, (corner & 2u) != 0u));
    let half = drawnHalf(m.along.zw);
    // Room for the rim and the soft edge, and a texel more in which the height is right and nothing is pressed.
    let reach = half + vec2<f32>(2.5 * edgeOf(half) + 1.5 * layer.texel);
    let local = side * reach;
    let place = m.along.xy * local.x + vec2<f32>(-m.along.y, m.along.x) * local.y;
    let at = (m.at.xz + place) * layer.toClip;
    var out: MarkOut;
    out.clip = vec4<f32>(at.x, -at.y, 0.0, 1.0);
    out.at = local;
    out.place = place;
    out.index = index;
    return out;
}

fn markHash(p: vec2<f32>) -> f32 {
    let q = fract(vec3<f32>(p.xyx) * 0.1031);
    let r = q + vec3<f32>(dot(q, q.yzx + vec3<f32>(33.33)));
    return fract((r.x + r.y) * r.z);
}
fn markNoise(p: vec2<f32>) -> f32 {
    let i = floor(p);
    let f = p - i;
    let u = f * f * (3.0 - 2.0 * f);
    return mix(mix(markHash(i), markHash(i + vec2<f32>(1.0, 0.0)), u.x),
               mix(markHash(i + vec2<f32>(0.0, 1.0)), markHash(i + vec2<f32>(1.0, 1.0)), u.x), u.y);
}

// Metres from the edge of an ellipse, near enough: under zero is inside.
fn ellipse(p: vec2<f32>, half: vec2<f32>) -> f32 {
    let k = length(p / half);
    return (k - 1.0) * min(half.x, half.y);
}
fn joined(a: f32, b: f32, k: f32) -> f32 {
    let h = clamp(0.5 + 0.5 * (b - a) / k, 0.0, 1.0);
    return mix(b, a, h) - k * h * (1.0 - h);
}

// Ground many feet have trodden: lumps and hollows about as big as a foot. It is a property of the place and not of the
// mark, so neighbouring patches agree where they meet, and the deepest of them is one piece of ground.
fn trodden(at: vec2<f32>) -> f32 {
    let lean = vec2<f32>(0.8 * at.x - 0.6 * at.y, 0.6 * at.x + 0.8 * at.y); // off the axes of the noise's own grid
    var lumps = markNoise(3.1 * lean);
    if (layer.texel < 0.1) {
        lumps = 0.62 * lumps + 0.38 * markNoise(7.7 * at + vec2<f32>(31.0, 17.0));
    }
    return lumps;
}

struct MarkTargets {
    @location(0) ground: vec4<f32>,
    @location(1) stain: vec4<f32>,
};

@fragment
fn fs_mark(in: MarkOut) -> MarkTargets {
    let m = marks[in.index];
    let half = drawnHalf(m.along.zw);
    let edge = edgeOf(half);
    let shape = m.at.w;
    if (shape == kWorn) {
        let there = 1.0 - smoothstep(0.35, 1.0, length(in.at / half));
        let ground = 0.4 + 0.6 * trodden(in.place + m.at.xz + layer.middle);
        var worn: MarkTargets;
        worn.ground = vec4<f32>(m.amount.x * there * ground, 0.0, 0.0, m.at.y + dot(m.slope.xy, in.place));
        worn.stain = vec4<f32>(m.stain.rgb, 1.0) * (m.stain.w * there * ground);
        return worn;
    }
    // No two edges alike, and none ruled: it wanders by a part of its softness.
    // Only the finest square can show it, and it is most of what a mark costs.
    var p = in.at;
    var uneven = 1.0;
    if (layer.texel < 0.02) {
        p = p + 0.7 * edge * (vec2<f32>(markNoise(in.at / (1.6 * edge) + m.amount.w), markNoise(in.at.yx / (1.6 * edge) + m.amount.w + 19.0)) - 0.5);
        uneven = 0.75 + 0.5 * markNoise(in.at / (3.0 * edge) + m.amount.w + 7.0);
    }
    var d = 0.0;
    var deep = 1.0;
    if (shape == kFoot) {
        let ball = ellipse(p - vec2<f32>(0.36 * half.x, 0.0), vec2<f32>(0.62 * half.x, half.y));
        let heel = ellipse(p + vec2<f32>(0.66 * half.x, 0.0), vec2<f32>(0.33 * half.x, 0.72 * half.y));
        let arch = ellipse(p + vec2<f32>(0.25 * half.x, 0.0), vec2<f32>(0.5 * half.x, 0.45 * half.y));
        d = joined(joined(ball, arch, 0.35 * half.y), heel, 0.35 * half.y);
        deep = 0.82 + 0.18 * smoothstep(0.15, 0.6, abs(p.x / half.x + 0.12)); // the heel and the ball press hardest
    } else if (shape == kHoof) {
        let toe = vec2<f32>(p.x, abs(p.y) - 0.52 * half.y);
        d = ellipse(toe, vec2<f32>(half.x, 0.44 * half.y));
    } else if (shape == kRound) {
        let k = clamp(length(p / half), 0.0, 1.0);
        d = ellipse(p, half);
        deep = 1.0 - 0.45 * k * k; // a bowl
    } else { // a piece of a trail: whole for as far as the next one starts, and soft at the sides
        d = abs(p.y) - half.y;
        let end = 1.0 - smoothstep(0.55 * half.x, half.x, abs(p.x));
        deep = end * (1.0 - 0.3 * (p.y / half.y) * (p.y / half.y));
    }
    let inside = 1.0 - smoothstep(-1.5 * edge, 0.45 * edge, d);
    let fine = min(m.along.z / half.x, 1.0) * min(m.along.w / half.y, 1.0);
    let out = max(d, 0.0) / edge;
    let rim = smoothstep(-0.8, 0.7, d / edge) * exp(-0.9 * out * out) * uneven;
    let seen = 1.0 - smoothstep(1.9, 2.45, out);
    let ends = select(1.0, deep, shape > kRound);
    var t: MarkTargets;
    t.ground = vec4<f32>(m.amount.x * inside * deep * fine, m.amount.y * rim * seen * fine * ends,
                         m.amount.z * (1.0 - smoothstep(-0.2, 2.2, d / edge)) * fine * ends, m.at.y + dot(m.slope.xy, in.place));
    let stain = m.stain.w * inside * fine * ends;
    t.stain = vec4<f32>(m.stain.rgb * stain, stain);
    return t;
}
