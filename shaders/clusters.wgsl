// Clustered forward light assignment (ADR-033). One thread per froxel of a 16x8x24 grid: build the
// froxel's view-space bounds, test every local light's sphere of influence against it and write the
// surviving indices. `shaders/lighting.wgsl` then reads only its own froxel, so meshes, procedural
// instances and SDF surfaces keep one shading path however many lights a world carries.
//
// Depth is sliced exponentially (Olsson et al. 2012), so slice k spans
// [near * (far/near)^(k/z), near * (far/near)^((k+1)/z)] and froxels stay roughly cubic.
//
// Output layout, one storage buffer: `count[cluster]` for every cluster, then a fixed block of
// MAX_PER_CLUSTER indices per cluster. Indices are local-light indices; the shading pass
// adds the number of directional lights, which are evaluated for every fragment instead.
//
// ADR-2219: a froxel reached by more than MAX_PER_CLUSTER lights keeps the ones with the largest
// estimated contribution at the froxel (peak / max(d^2, RANK_FLOOR), d to the froxel's nearest
// point), a tie going to the lower index, and writes them in ascending index order -- so a froxel
// at or under the cap writes exactly the list it always did. Stateless: the same inputs build the
// same lists, whatever frame came before. `assignClusters` (src/rendering/light_data.cpp) is the
// CPU reference; `count` stays the stored list length (never above the cap).
//
// ADR-2515: `options.x == 1` writes every froxel's list in rank order instead, best first (score descending, the lower
// index on a tie), so a consumer's "first N" -- a material tier's local-light budget above all -- keeps the brightest.
// Only the Draft city treatment sets it (live only); every Full and offline frame writes index order, as before.

const MAX_PER_CLUSTER: u32 = 64u;  // = rendering::kMaxLightsPerCluster
const RANK_FLOOR: f32 = 0.01;      // = rendering::kClusterRankFloor
const MAX_CLUSTER_LIGHTS: u32 = 256u;

struct ClusterParams {
    grid: vec4<u32>,   // x, y, z froxel counts, w = local light count
    depth: vec4<f32>,  // near, far, tan(fovY/2) * aspect, tan(fovY/2)
    // xyz = the light's position in view space, w = its influence radius.
    lights: array<vec4<f32>, 256>,
    // ADR-2219: light n's peak (`rendering::lightPeak`) in peaks[n / 4][n % 4].
    peaks: array<vec4<f32>, 64>,
    // ADR-2515: x = 1 for rank order (rendering::ClusterOrder::Rank), 0 for index order; yzw unused.
    options: vec4<u32>,
};

@group(0) @binding(0) var<uniform> params: ClusterParams;
@group(0) @binding(1) var<storage, read_write> clusters: array<u32>;

fn sliceNear(k: u32) -> f32 {
    let near = max(params.depth.x, 1e-4);
    let ratio = max(params.depth.y / near, 1.0001);
    return near * pow(ratio, f32(k) / f32(params.grid.z));
}

@compute @workgroup_size(4, 4, 4)
fn cs_build(@builtin(global_invocation_id) gid: vec3<u32>) {
    if (gid.x >= params.grid.x || gid.y >= params.grid.y || gid.z >= params.grid.z) {
        return;
    }
    let cluster = (gid.z * params.grid.y + gid.y) * params.grid.x + gid.x;
    let clusterCount = params.grid.x * params.grid.y * params.grid.z;

    // The froxel's view-space bounds. The camera looks down -Z, so both z values are negative.
    let x0 = 2.0 * f32(gid.x) / f32(params.grid.x) - 1.0;
    let x1 = 2.0 * f32(gid.x + 1u) / f32(params.grid.x) - 1.0;
    let y0 = 2.0 * f32(gid.y) / f32(params.grid.y) - 1.0;
    let y1 = 2.0 * f32(gid.y + 1u) / f32(params.grid.y) - 1.0;
    let d0 = sliceNear(gid.z);
    let d1 = sliceNear(gid.z + 1u);
    let tx = params.depth.z;
    let ty = params.depth.w;
    let xs = vec4<f32>(x0 * tx * d0, x1 * tx * d0, x0 * tx * d1, x1 * tx * d1);
    let ys = vec4<f32>(y0 * ty * d0, y1 * ty * d0, y0 * ty * d1, y1 * ty * d1);
    let lo = vec3<f32>(min(min(xs.x, xs.y), min(xs.z, xs.w)), min(min(ys.x, ys.y), min(ys.z, ys.w)), -d1);
    let hi = vec3<f32>(max(max(xs.x, xs.y), max(xs.z, xs.w)), max(max(ys.x, ys.y), max(ys.z, ys.w)), -d0);

    var keepIndex: array<u32, MAX_PER_CLUSTER>;
    var keepScore: array<f32, MAX_PER_CLUSTER>;
    var count = 0u;
    var worst = 0u;       // the slot of the lowest-ranked survivor, once the list is full
    var overflowed = false;
    let lightCount = min(params.grid.w, MAX_CLUSTER_LIGHTS);
    for (var i = 0u; i < lightCount; i = i + 1u) {
        let light = params.lights[i];
        if (light.w <= 0.0) {
            continue;
        }
        let closest = clamp(light.xyz, lo, hi);
        let delta = light.xyz - closest;
        let d2 = dot(delta, delta);
        // Written as the old test negated, so a NaN still reaches nothing.
        if (!(d2 <= light.w * light.w)) {
            continue;
        }
        let score = params.peaks[i / 4u][i % 4u] / max(d2, RANK_FLOOR);
        if (count < MAX_PER_CLUSTER) {
            keepIndex[count] = i;
            keepScore[count] = score;
            count = count + 1u;
            if (count == MAX_PER_CLUSTER) {
                worst = worstSlot(&keepIndex, &keepScore);
            }
            continue;
        }
        // Full. `i` is higher than every survivor's index, so it wins only on a strictly higher
        // score -- the (score desc, index asc) order, exactly.
        overflowed = true;
        if (score > keepScore[worst]) {
            keepIndex[worst] = i;
            keepScore[worst] = score;
            worst = worstSlot(&keepIndex, &keepScore);
        }
    }
    if (params.options.x == 1u) {
        // ADR-2515: rank order, best first -- (score desc, index asc), the order the survivors were chosen by
        // (insertion sort, at most MAX_PER_CLUSTER; uniform per dispatch).
        for (var a = 1u; a < count; a = a + 1u) {
            let v = keepIndex[a];
            let sv = keepScore[a];
            var b = a;
            while (b > 0u && (keepScore[b - 1u] < sv || (keepScore[b - 1u] == sv && keepIndex[b - 1u] > v))) {
                keepIndex[b] = keepIndex[b - 1u];
                keepScore[b] = keepScore[b - 1u];
                b = b - 1u;
            }
            keepIndex[b] = v;
            keepScore[b] = sv;
        }
    } else if (overflowed) {
        // Replacements broke index order; restore it (insertion sort, at most MAX_PER_CLUSTER).
        for (var a = 1u; a < count; a = a + 1u) {
            let v = keepIndex[a];
            var b = a;
            while (b > 0u && keepIndex[b - 1u] > v) {
                keepIndex[b] = keepIndex[b - 1u];
                b = b - 1u;
            }
            keepIndex[b] = v;
        }
    }
    for (var w = 0u; w < count; w = w + 1u) {
        clusters[clusterCount + cluster * MAX_PER_CLUSTER + w] = keepIndex[w];
    }
    clusters[cluster] = count;
}

// The survivor that loses first: the lowest score, and of equal scores the highest index.
fn worstSlot(index: ptr<function, array<u32, MAX_PER_CLUSTER>>,
             score: ptr<function, array<f32, MAX_PER_CLUSTER>>) -> u32 {
    var slot = 0u;
    for (var s = 1u; s < MAX_PER_CLUSTER; s = s + 1u) {
        let a = (*score)[s];
        let b = (*score)[slot];
        if (a < b || (a == b && (*index)[s] > (*index)[slot])) {
            slot = s;
        }
    }
    return slot;
}
