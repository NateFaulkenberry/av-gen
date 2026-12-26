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
    slope: vec4<f32>,  // xy = how the ground climbs along x and z; of worn ground z = how much prints cover, w = their length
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
// A broad foot's edge is as soft as a slender one's of its length.
fn edgeOf(half: vec2<f32>, shape: f32) -> f32 {
    return max(0.32 * min(min(half.x, half.y), select(1.0, 0.4, shape == kFoot) * half.x), 1.2 * layer.texel);
}

@vertex
fn vs_mark(@builtin(vertex_index) corner: u32, @builtin(instance_index) index: u32) -> MarkOut {
    let m = marks[index];
    let side = vec2<f32>(select(-1.0, 1.0, (corner & 1u) != 0u), select(-1.0, 1.0, (corner & 2u) != 0u));
    let half = drawnHalf(m.along.zw);
    // Room for the rim and the soft edge, and a texel more in which the height is right and nothing is pressed.
    let reach = half + vec2<f32>(2.5 * edgeOf(half, m.at.w) + 1.5 * layer.texel);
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

// Ground many feet have trodden: their prints, one over another, in ground that is broken up between them. What is where is
// a property of the place and not of the mark, so neighbouring patches agree where they meet and make one piece of ground.
struct Trodden {
    deep: f32,  // 0..1, of a print's depth
    edge: f32,  // 0..1, of its rim
    print: f32, // 0..1: in a print
};
fn trodden(at: vec2<f32>, way: vec2<f32>, size: f32, cover: f32) -> Trodden {
    var out: Trodden;
    let half = max(vec2<f32>(0.5, 0.26) * size, vec2<f32>(0.75 * layer.texel));
    let soft = max(0.25 * half.y, 1.2 * layer.texel);
    let pitch = 0.95 * size;
    // The four whose print can reach here; and where it is much trodden four more, between those and over them.
    for (var k = 0; k < select(4, 8, cover > 0.3); k = k + 1) {
        let sheet = f32(k >> 2u);
        let c = floor(at / pitch - vec2<f32>(0.5 + 0.5 * sheet)) + vec2<f32>(f32(k & 1), f32((k >> 1u) & 1)) + 0.5 * sheet;
        let a = markHash(c + vec2<f32>(0.37, 5.1));
        let b = markHash(c + vec2<f32>(17.3, 2.9));
        let there = smoothstep(a, a + 0.12, 1.12 * clamp(2.0 * cover - sheet * 0.6, 0.0, 1.0));
        if (there <= 0.0) {
            continue;
        }
        let turn = 0.9 * (b - 0.5);
        let along = normalize(way + turn * vec2<f32>(-way.y, way.x));
        let off = at - (c + vec2<f32>(0.5) + 0.5 * (vec2<f32>(b, markHash(c + vec2<f32>(8.7, 23.0))) - 0.5)) * pitch;
        let p = vec2<f32>(dot(off, along), dot(off, vec2<f32>(-along.y, along.x)));
        let d = min(ellipse(p - vec2<f32>(0.36 * half.x, 0.0), vec2<f32>(0.62 * half.x, half.y)),
                    ellipse(p + vec2<f32>(0.55 * half.x, 0.0), vec2<f32>(0.45 * half.x, 0.74 * half.y)));
        out.print = max(out.print, there * (1.0 - smoothstep(-1.5 * soft, 0.45 * soft, d)));
        out.edge = max(out.edge, there * smoothstep(-0.8 * soft, 0.7 * soft, d) * exp(-0.9 * pow(max(d, 0.0) / soft, 2.0)));
    }
    let lumps = markNoise(1.7 * at / size);
    out.deep = max(out.print, cover * (0.2 + 0.5 * lumps));
    return out;
}

struct MarkTargets {
    @location(0) ground: vec4<f32>,
    @location(1) stain: vec4<f32>,
};

@fragment
fn fs_mark(in: MarkOut) -> MarkTargets {
    let m = marks[in.index];
    let half = drawnHalf(m.along.zw);
    let shape = m.at.w;
    let edge = edgeOf(half, shape);
    if (shape == kWorn) {
        // It thins out towards its edge, a print at a time.
        let cover = m.slope.z * (1.0 - smoothstep(0.55, 1.0, length(in.at / half)));
        let is = trodden(in.place + m.at.xz + layer.middle, m.along.xy, m.slope.w, cover);
        var worn: MarkTargets;
        worn.ground = vec4<f32>(m.amount.x * is.deep, m.amount.y * is.edge, 0.0, m.at.y + dot(m.slope.xy, in.place));
        // Pressed ground is darker than loose, in the shade too.
        let pressed = select(0.0, 0.36, m.amount.x > 0.0) * cover * (0.55 + 0.45 * is.deep);
        let stain = m.stain.w * is.print;
        worn.stain = vec4<f32>(m.stain.rgb * stain, max(stain, pressed * (1.0 - stain)));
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
        // Narrower between the two, by less the broader the foot.
        let broad = smoothstep(0.4, 0.7, half.y / half.x);
        let arch = ellipse(p + vec2<f32>(0.25 * half.x, 0.0), vec2<f32>((0.5 + 0.15 * broad) * half.x, (0.45 + 0.2 * broad) * half.y));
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
