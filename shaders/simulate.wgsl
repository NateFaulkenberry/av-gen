// Grid field simulation (ADR-032): the GPU twin of spatial::GridField::step(). One kernel per
// stage, in the order inject -> advect -> {reaction | snapshot -> diffuse x N -> dissipate}.
// A frame's whole sub-step chain is encoded into one compute pass: in a compute pass the usage
// scope is a single dispatch, so the ping-pong buffers may swap between readable and writable
// from one dispatch to the next (that is why the diffusion snapshot is a kernel and not a buffer
// copy - a copy would have to split the pass). Every
// kernel is a gather: a thread writes only its own cell and reads whatever it likes, so there
// are no atomics and no ordering between threads - the result is a pure function of the input
// state, the parameters and the fixed sub-step. rendering::Simulation drives the passes and
// copies the final state into the shared grid table fields.wgsl samples.
//
// Bindings (group 0): 0 = SimUniforms (dynamic offset, one 256-byte slot per grid), 1 = the
// destination buffer (read_write storage), 2 = the source buffer (read-only), 3 = the state the
// diffusion sweeps started from (read-only; unused by the other kernels), 4 = THIS STEP's field
// block (dynamic offset: packed at the step's own second, ADR-1119), 5 = the agents (ADR-1120),
// 6 = the agents' u32 fixed-point deposits, one per float of the table (ADR-1120), 15 = the grid table
// (declared by fields.wgsl; a velocity or injection field may itself be a Grid field, which then reads
// the previous frame's state). Mirrors rendering/simulation.hpp.
//
// ADR-1120, agents: the one non-gather kernel. Deposits are atomicAdd on u32 fixed point (1/4096), so
// their order cannot change the sum and the step stays bit-exact run to run. Sensing reads only the
// previous step's trail; randomness is a hash of (agent, step); the step index is the field block's
// pad0.
#include "fields.wgsl"

struct SimUniforms {
    res: vec4<u32>,       // resolution.xyz, components per cell
    layout0: vec4<u32>,   // grid offset in floats, cell count, wrap (0 clamp, 1 wrap), pad
    bounds0: vec4<f32>,   // boundsMin.xyz, dt (seconds)
    bounds1: vec4<f32>,   // boundsMax.xyz, time (seconds)
    params0: vec4<f32>,   // injectRate, advect, diffusion, dissipation
    params1: vec4<f32>,   // feed, kill, diffusionA, diffusionB
    slots: vec4<i32>,     // injection field slot, velocity field slot, mode, deposit field slot
    agents: vec4<u32>,    // ADR-1120: count, species, offset (agents), seed
    agentSense: vec4<f32>,   // sensorAngle, sensorDistance (cells), turnAngle, stepSize (cells)
    agentDeposit: vec4<f32>, // depositAmount, repel, fixed-point scale, w = a scalar grid's ceiling (ADR-1163; 0 = none)
    // ADR-1201, excitable grids:
    excite0: vec4<f32>,      // threshold, coupling, waveSpeed, riseRate
    excite1: vec4<f32>,      // excitationDecay, refractoryTime, refractoryStrength, energyTime
    excite2: vec4<f32>,      // wakeTime, noise, ceiling (0 = none), pad
    exciteSlots: vec4<u32>,  // conductivity field slot (i32 bits, -1 none), noise epoch (steps), seed, pad
    // ADR-1451, reaction-diffusion grids reuse the excite lanes: excite0 = (feedB, killB, speed, iterations),
    // exciteSlots.x = the regime field slot (i32 bits, -1 none).
    // ADR-1450, oscillator grids: excite0 = (frequency, spread, phaseLag, coupling), excite1 = (linkRange, linkWeight,
    // populationMix, detune), excite2 = (crossCoupling, noise, persistence, speed), exciteSlots = (coupling-mask slot,
    // frequency-field slot (both i32 bits, -1 none), seed, couplingRadius | links << 8 | iterations << 16).
};

const SIM_MODE_SCALAR: i32 = 0;
const SIM_MODE_VECTOR: i32 = 1;
const SIM_MODE_REACTION: i32 = 2;
const SIM_MODE_AGENTS: i32 = 3;
const SIM_MODE_EXCITABLE: i32 = 4;
const SIM_MODE_BAKE: i32 = 5; // ADR-1407
const SIM_MODE_OSCILLATOR: i32 = 6; // ADR-1450
const SIM_TWO_PI: f32 = 6.283185307179586;

@group(0) @binding(0) var<uniform> sim: SimUniforms;
@group(0) @binding(1) var<storage, read_write> dst: array<f32>;
@group(0) @binding(2) var<storage, read> src: array<f32>;
@group(0) @binding(3) var<storage, read> initial: array<f32>;
@group(0) @binding(4) var<uniform> fieldBlock: FieldBlock;
@group(0) @binding(5) var<storage, read_write> agents: array<vec4<f32>>;
@group(0) @binding(6) var<storage, read_write> deposits: array<atomic<u32>>;

fn simCells() -> u32 {
    return sim.res.x * sim.res.y * sim.res.z;
}

fn simCoords(i: u32) -> vec3<i32> {
    let plane = sim.res.x * sim.res.y;
    let z = i / plane;
    let rest = i - z * plane;
    let y = rest / sim.res.x;
    let x = rest - y * sim.res.x;
    return vec3<i32>(i32(x), i32(y), i32(z));
}

fn simBase(c: vec3<i32>) -> u32 {
    let nx = i32(sim.res.x);
    let ny = i32(sim.res.y);
    return sim.layout0.x + u32(((c.z * ny + c.y) * nx + c.x) * i32(sim.res.w));
}

fn simCellSize() -> vec3<f32> {
    return (sim.bounds1.xyz - sim.bounds0.xyz) / vec3<f32>(f32(sim.res.x), f32(sim.res.y), f32(sim.res.z));
}

fn simCellCenter(c: vec3<i32>) -> vec3<f32> {
    return sim.bounds0.xyz + (vec3<f32>(c) + vec3<f32>(0.5)) * simCellSize();
}

fn simWrapAxis(i: i32, n: i32) -> i32 {
    if (sim.layout0.z == 1u) {
        let m = i % n;
        return select(m, m + n, m < 0);
    }
    return clamp(i, 0, n - 1);
}

// One component of the source buffer with the wrap rule (spatial::GridField::at).
fn simRead(i: i32, j: i32, k: i32, c: i32) -> f32 {
    if (c < 0 || c >= i32(sim.res.w)) {
        return 0.0;
    }
    let cc = vec3<i32>(simWrapAxis(i, i32(sim.res.x)), simWrapAxis(j, i32(sim.res.y)), simWrapAxis(k, i32(sim.res.z)));
    return src[simBase(cc) + u32(c)];
}

fn simReadInitial(i: i32, j: i32, k: i32, c: i32) -> f32 {
    if (c < 0 || c >= i32(sim.res.w)) {
        return 0.0;
    }
    let cc = vec3<i32>(simWrapAxis(i, i32(sim.res.x)), simWrapAxis(j, i32(sim.res.y)), simWrapAxis(k, i32(sim.res.z)));
    return initial[simBase(cc) + u32(c)];
}

// Continuous cell coordinate of a point (cell i is centred at i), as spatial::gridCoord.
fn simCoord(p: vec3<f32>) -> vec3<f32> {
    let extent = max(sim.bounds1.xyz - sim.bounds0.xyz, vec3<f32>(1e-6));
    let inv = vec3<f32>(1.0) / extent;
    return (p - sim.bounds0.xyz) * inv * vec3<f32>(f32(sim.res.x), f32(sim.res.y), f32(sim.res.z)) - vec3<f32>(0.5);
}

fn simTrilinear(coord: vec3<f32>, c: i32) -> f32 {
    let base = floor(coord);
    let f = coord - base;
    let i = i32(base.x);
    let j = i32(base.y);
    let k = i32(base.z);
    let c000 = simRead(i, j, k, c);
    let c100 = simRead(i + 1, j, k, c);
    let c010 = simRead(i, j + 1, k, c);
    let c110 = simRead(i + 1, j + 1, k, c);
    let c001 = simRead(i, j, k + 1, c);
    let c101 = simRead(i + 1, j, k + 1, c);
    let c011 = simRead(i, j + 1, k + 1, c);
    let c111 = simRead(i + 1, j + 1, k + 1, c);
    let x00 = c000 + (c100 - c000) * f.x;
    let x10 = c010 + (c110 - c010) * f.x;
    let x01 = c001 + (c101 - c001) * f.x;
    let x11 = c011 + (c111 - c011) * f.x;
    let y0 = x00 + (x10 - x00) * f.y;
    let y1 = x01 + (x11 - x01) * f.y;
    return y0 + (y1 - y0) * f.z;
}

// ---- kernels -----------------------------------------------------------------------------------

// dst = src. Snapshots the state the diffusion sweeps relax towards (cs_diffuse's `initial`).
@compute @workgroup_size(64)
fn cs_copy(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x;
    if (i >= simCells()) {
        return;
    }
    let base = simBase(simCoords(i));
    let comps = i32(sim.res.w);
    for (var k = 0; k < comps; k = k + 1) {
        dst[base + u32(k)] = src[base + u32(k)];
    }
}

// dst = src + injectRate * dt * field(cellCentre). Scalar / reaction grids take the field's
// scalar reading (clamped at 0) into the pattern channel; vector grids take its vector.
@compute @workgroup_size(64)
fn cs_inject(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x;
    if (i >= simCells()) {
        return;
    }
    let c = simCoords(i);
    let base = simBase(c);
    let comps = i32(sim.res.w);
    for (var k = 0; k < comps; k = k + 1) {
        dst[base + u32(k)] = src[base + u32(k)];
    }
    let slot = sim.slots.x;
    if (slot < 0) {
        return;
    }
    let p = simCellCenter(c);
    let amount = sim.params0.x * sim.bounds0.w;
    if (sim.slots.z == SIM_MODE_VECTOR) {
        let v = fieldVector(slot, p);
        dst[base] = dst[base] + amount * v.x;
        dst[base + 1u] = dst[base + 1u] + amount * v.y;
        dst[base + 2u] = dst[base + 2u] + amount * v.z;
        return;
    }
    let channel = select(0u, 1u, sim.slots.z == SIM_MODE_REACTION);
    var injected = dst[base + channel] + amount * max(0.0, fieldScalar(slot, p));
    // ADR-1163: a scalar grid saturates at its ceiling (0 = unbounded).
    if (sim.slots.z == SIM_MODE_SCALAR && sim.agentDeposit.w > 0.0) {
        injected = min(injected, sim.agentDeposit.w);
    }
    dst[base + channel] = injected;
}

// ADR-1407: a bake grid is its source field at every cell centre, at the frame's clock (signed; no rate, no state).
@compute @workgroup_size(64)
fn cs_bake(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x;
    if (i >= simCells()) {
        return;
    }
    let c = simCoords(i);
    let slot = sim.slots.x;
    dst[simBase(c)] = select(0.0, fieldScalar(slot, simCellCenter(c)), slot >= 0);
}

// ADR-3148: an animated volume. The CPU wrote the clock's earlier frame into `initial` and the later one into `src` (in
// the grid's own range); the grid is their blend by excite0.x. Stateless: a pure function of the clock.
@compute @workgroup_size(64)
fn cs_frames(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x;
    if (i >= simCells()) {
        return;
    }
    let b = simBase(simCoords(i));
    dst[b] = mix(initial[b], src[b], sim.excite0.x);
}

// Semi-Lagrangian advection: back-trace the cell centre by the velocity field and gather.
@compute @workgroup_size(64)
fn cs_advect(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x;
    if (i >= simCells()) {
        return;
    }
    let c = simCoords(i);
    let base = simBase(c);
    let comps = i32(sim.res.w);
    let slot = sim.slots.y;
    if (slot < 0) {
        for (var k = 0; k < comps; k = k + 1) {
            dst[base + u32(k)] = src[base + u32(k)];
        }
        return;
    }
    let centre = simCellCenter(c);
    let v = fieldVector(slot, centre) * sim.params0.y;
    let source = simCoord(centre - v * sim.bounds0.w);
    for (var k = 0; k < comps; k = k + 1) {
        dst[base + u32(k)] = simTrilinear(source, k);
    }
}

// One Jacobi sweep: (initial + a * sum(6 neighbours of src)) / (1 + 6a), a = diffusion * dt.
@compute @workgroup_size(64)
fn cs_diffuse(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x;
    if (i >= simCells()) {
        return;
    }
    let c = simCoords(i);
    let base = simBase(c);
    let comps = i32(sim.res.w);
    let a = sim.params0.z * sim.bounds0.w;
    for (var k = 0; k < comps; k = k + 1) {
        let sum = simRead(c.x - 1, c.y, c.z, k) + simRead(c.x + 1, c.y, c.z, k) +
                  simRead(c.x, c.y - 1, c.z, k) + simRead(c.x, c.y + 1, c.z, k) +
                  simRead(c.x, c.y, c.z - 1, k) + simRead(c.x, c.y, c.z + 1, k);
        dst[base + u32(k)] = (simReadInitial(c.x, c.y, c.z, k) + a * sum) / (1.0 + 6.0 * a);
    }
}

// dst = src * max(0, 1 - dissipation * dt).
@compute @workgroup_size(64)
fn cs_dissipate(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x;
    if (i >= simCells()) {
        return;
    }
    let base = simBase(simCoords(i));
    let keep = max(0.0, 1.0 - sim.params0.w * sim.bounds0.w);
    let comps = i32(sim.res.w);
    for (var k = 0; k < comps; k = k + 1) {
        dst[base + u32(k)] = src[base + u32(k)] * keep;
    }
}

// Gray-Scott, explicit Euler (Pearson 1993): the 6-neighbour Laplacian in a volume, the isotropic 9-point one on a
// plane (ADR-1451). One dispatch is one of the sub-step's `iterations` steps of dt * speed / iterations; the regime field
// blends (feed, kill) toward (feedB, killB) per cell.
@compute @workgroup_size(64)
fn cs_reaction(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x;
    if (i >= simCells()) {
        return;
    }
    let c = simCoords(i);
    let base = simBase(c);
    let speed = select(1.0, sim.excite0.z, sim.excite0.z > 0.0);
    let dt = sim.bounds0.w * speed / max(sim.excite0.w, 1.0);
    let a = simRead(c.x, c.y, c.z, 0);
    let b = simRead(c.x, c.y, c.z, 1);
    var la: f32;
    var lb: f32;
    if (sim.res.y == 1u) {
        let aa = simRead(c.x - 1, c.y, c.z, 0) + simRead(c.x + 1, c.y, c.z, 0) + simRead(c.x, c.y, c.z - 1, 0) +
                 simRead(c.x, c.y, c.z + 1, 0);
        let ad = simRead(c.x - 1, c.y, c.z - 1, 0) + simRead(c.x + 1, c.y, c.z - 1, 0) +
                 simRead(c.x - 1, c.y, c.z + 1, 0) + simRead(c.x + 1, c.y, c.z + 1, 0);
        let ba = simRead(c.x - 1, c.y, c.z, 1) + simRead(c.x + 1, c.y, c.z, 1) + simRead(c.x, c.y, c.z - 1, 1) +
                 simRead(c.x, c.y, c.z + 1, 1);
        let bd = simRead(c.x - 1, c.y, c.z - 1, 1) + simRead(c.x + 1, c.y, c.z - 1, 1) +
                 simRead(c.x - 1, c.y, c.z + 1, 1) + simRead(c.x + 1, c.y, c.z + 1, 1);
        la = (4.0 * aa + ad - 20.0 * a) * (1.0 / 6.0);
        lb = (4.0 * ba + bd - 20.0 * b) * (1.0 / 6.0);
    } else {
        la = simRead(c.x - 1, c.y, c.z, 0) + simRead(c.x + 1, c.y, c.z, 0) + simRead(c.x, c.y - 1, c.z, 0) +
             simRead(c.x, c.y + 1, c.z, 0) + simRead(c.x, c.y, c.z - 1, 0) + simRead(c.x, c.y, c.z + 1, 0) -
             6.0 * a;
        lb = simRead(c.x - 1, c.y, c.z, 1) + simRead(c.x + 1, c.y, c.z, 1) + simRead(c.x, c.y - 1, c.z, 1) +
             simRead(c.x, c.y + 1, c.z, 1) + simRead(c.x, c.y, c.z - 1, 1) + simRead(c.x, c.y, c.z + 1, 1) -
             6.0 * b;
    }
    var feed = sim.params1.x;
    var kill = sim.params1.y;
    let regime = bitcast<i32>(sim.exciteSlots.x);
    if (regime >= 0) {
        let w = clamp(fieldScalar(regime, simCellCenter(c)), 0.0, 1.0);
        feed = feed + (sim.excite0.x - feed) * w;
        kill = kill + (sim.excite0.y - kill) * w;
    }
    let reaction = a * b * b;
    dst[base] = clamp(a + (sim.params1.z * la - reaction + feed * (1.0 - a)) * dt, 0.0, 1.0);
    dst[base + 1u] = clamp(b + (sim.params1.w * lb + reaction - (kill + feed) * b) * dt, 0.0, 1.0);
}

// ---- agents (ADR-1120) ---------------------------------------------------------------------------
// An agents grid is a plane (res.y = 1); an agent is (x, z in cells, heading in radians, species).

fn simMix(v: u32) -> u32 {
    var x = v;
    x = x ^ (x >> 16u);
    x = x * 0x7feb352du;
    x = x ^ (x >> 15u);
    x = x * 0x846ca68bu;
    x = x ^ (x >> 16u);
    return x;
}

fn simHash(a: u32, b: u32, c: u32) -> u32 {
    return simMix((a * 0x8da6b343u) ^ simMix((b * 0xd8163841u) ^ simMix(c)));
}

fn simUnit(h: u32) -> f32 {
    return f32(h >> 8u) * (1.0 / 16777216.0);
}

// Wraps a continuous cell coordinate into [0, n) (wrap grids) or clamps it (clamp grids).
fn agentWrap(x: f32, n: f32) -> f32 {
    if (sim.layout0.z == 1u) {
        return x - floor(x / n) * n;
    }
    return clamp(x, 0.0, n - 0.001);
}

// What an agent of `species` smells at (x, z): its own trail, less `repel` of the others'.
fn agentSense(x: f32, z: f32, species: u32) -> f32 {
    let nx = f32(sim.res.x);
    let nz = f32(sim.res.z);
    let i = i32(floor(agentWrap(x, nx)));
    let k = i32(floor(agentWrap(z, nz)));
    let base = simBase(vec3<i32>(i, 0, k));
    var others = 0.0;
    for (var c = 0u; c < 3u; c = c + 1u) {
        if (c < sim.agents.y && c != species) {
            others = others + src[base + c];
        }
    }
    return src[base + species] - sim.agentDeposit.y * others;
}

fn agentWorld(x: f32, z: f32) -> vec3<f32> {
    let extent = sim.bounds1.xyz - sim.bounds0.xyz;
    return vec3<f32>(sim.bounds0.x + x / f32(sim.res.x) * extent.x, sim.bounds0.y + 0.5 * extent.y,
                     sim.bounds0.z + z / f32(sim.res.z) * extent.z);
}

// Seeds every agent from a hash of its index and the grid's seed: anywhere on the plane, any heading.
@compute @workgroup_size(64)
fn cs_agents_init(@builtin(global_invocation_id) gid: vec3<u32>) {
    let a = gid.x;
    if (a >= sim.agents.x) {
        return;
    }
    let seed = sim.agents.w;
    let x = simUnit(simHash(a, seed, 1u)) * f32(sim.res.x);
    let z = simUnit(simHash(a, seed, 2u)) * f32(sim.res.z);
    let heading = simUnit(simHash(a, seed, 3u)) * SIM_TWO_PI;
    agents[sim.agents.z + a] = vec4<f32>(x, z, heading, f32(a % max(sim.agents.y, 1u)));
}

// Sense, turn, move, deposit (Jones 2010's rule, three species that attract their own and avoid the others).
@compute @workgroup_size(64)
fn cs_agents_move(@builtin(global_invocation_id) gid: vec3<u32>) {
    let a = gid.x;
    if (a >= sim.agents.x) {
        return;
    }
    let index = sim.agents.z + a;
    let agent = agents[index];
    var x = agent.x;
    var z = agent.y;
    var h = agent.z;
    let species = u32(agent.w + 0.5);
    let sa = sim.agentSense.x;
    let sd = sim.agentSense.y;
    let turn = sim.agentSense.z;
    let front = agentSense(x + cos(h) * sd, z + sin(h) * sd, species);
    let left = agentSense(x + cos(h + sa) * sd, z + sin(h + sa) * sd, species);
    let right = agentSense(x + cos(h - sa) * sd, z + sin(h - sa) * sd, species);
    let step = fieldBlock.pad0;
    let r = simUnit(simHash(a, step, sim.agents.w));
    if (front >= left && front >= right) {
        // straight on
    } else if (left > right) {
        h = h + turn;
    } else if (right > left) {
        h = h - turn;
    } else {
        h = h + select(-turn, turn, r < 0.5);
    }
    let dt = sim.bounds0.w;
    // A vector field steers: the heading turns towards its direction by advect * dt, at most `turn`.
    let velocitySlot = sim.slots.y;
    if (velocitySlot >= 0 && sim.params0.y != 0.0) {
        let v = fieldVector(velocitySlot, agentWorld(x, z));
        let side = cos(h) * v.z - sin(h) * v.x;
        h = h + clamp(side * sim.params0.y * dt, -turn, turn);
    }
    h = h - floor(h / SIM_TWO_PI) * SIM_TWO_PI;
    let nx = f32(sim.res.x);
    let nz = f32(sim.res.z);
    var nxp = x + cos(h) * sim.agentSense.w;
    var nzp = z + sin(h) * sim.agentSense.w;
    if (sim.layout0.z != 1u && (nxp < 0.0 || nxp >= nx || nzp < 0.0 || nzp >= nz)) {
        h = h + 3.14159265; // clamp grids: turn back at the edge
        h = h - floor(h / SIM_TWO_PI) * SIM_TWO_PI;
    }
    x = agentWrap(nxp, nx);
    z = agentWrap(nzp, nz);
    // The deposit, scaled by the deposit field (an audio field, typically) heard in this species' band.
    var amount = sim.agentDeposit.x;
    let depositSlot = sim.slots.w;
    if (depositSlot >= 0) {
        fieldElement = (f32(species) + 0.5) / 3.0;
        amount = amount * max(0.0, fieldScalar(depositSlot, agentWorld(x, z)));
    }
    let q = u32(clamp(amount, 0.0, 64.0) * sim.agentDeposit.z + 0.5);
    let base = simBase(vec3<i32>(i32(floor(x)), 0, i32(floor(z))));
    atomicAdd(&deposits[base + species], q);
    agents[index] = vec4<f32>(x, z, h, agent.w);
}

// The trail: blur by `diffusion` (3 x 3 in the plane), fade by `dissipation`, add this step's deposits,
// clear them; channel 3 is the sum of the species' trails.
@compute @workgroup_size(64)
fn cs_agents_resolve(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x;
    if (i >= simCells()) {
        return;
    }
    let c = simCoords(i);
    let base = simBase(c);
    let keep = max(0.0, 1.0 - sim.params0.w * sim.bounds0.w);
    var total = 0.0;
    for (var ch = 0; ch < 3; ch = ch + 1) {
        var v = 0.0;
        if (u32(ch) < sim.agents.y) {
            var blur = 0.0;
            for (var dz = -1; dz <= 1; dz = dz + 1) {
                for (var dx = -1; dx <= 1; dx = dx + 1) {
                    blur = blur + simRead(c.x + dx, 0, c.z + dz, ch);
                }
            }
            blur = blur / 9.0;
            let here = simRead(c.x, 0, c.z, ch);
            let deposited = f32(atomicLoad(&deposits[base + u32(ch)])) / sim.agentDeposit.z;
            v = (here + (blur - here) * sim.params0.z) * keep + deposited;
            atomicStore(&deposits[base + u32(ch)], 0u);
        }
        dst[base + u32(ch)] = v;
        total = total + v;
    }
    dst[base + 3u] = total;
}

// ---- excitable medium (ADR-1201) ------------------------------------------------------------------
// The GPU twin of stepExcitable() in src/spatial/grid_field.cpp: one gather kernel is the whole step. A cell
// is (u excitation, r refractory, e energy, w wake) on an XZ plane. r is 1 when a cell fires and
// exp(-age / refractoryTime) after, so it is also the clock a neighbour reads: neighbour j's front reaches
// this cell d / waveSpeed seconds after j fired. A front that arrived within the last two steps (j's firing
// is only seen a step late) fires this cell if the drive beats the refractory threshold, and the cell's own
// r is set from the exact arrival, so no step quantises the front and its speed is waveSpeed in m/s.

const EXCITE_FLUSH: f32 = 1e-20;      // below this a channel is 0 (Metal flushes denormals; the CPU matches)
const EXCITE_SAME_FRONT: f32 = 1e-5;  // seconds: one front never fires a cell twice through the window

fn exciteFlush(v: f32) -> f32 {
    return select(v, 0.0, v < EXCITE_FLUSH);
}

// The neighbours' r over an 8 x 8 tile and its 2-cell halo, loaded once per workgroup: each cell then reads its
// 20 neighbours from workgroup memory instead of 20 strided global loads (measured: ADR-1201, cost). A cell
// outside a clamp grid holds 0, which reads as "never fired" -- exactly what the CPU's skip means.
const EXCITE_TILE: i32 = 8;
const EXCITE_SPAN: i32 = 12; // the tile and its halo of 2 on each side
var<workgroup> exciteR: array<f32, 144>;

// One workgroup per 8 x 8 tile (rendering::Simulation dispatches ceil(x / 8) * ceil(z / 8) of them).
@compute @workgroup_size(64)
fn cs_excite(@builtin(workgroup_id) wg: vec3<u32>, @builtin(local_invocation_index) li: u32) {
    let nx = i32(sim.res.x);
    let nz = i32(sim.res.z);
    let tilesX = (sim.res.x + 7u) / 8u;
    let tx = i32(wg.x % tilesX) * EXCITE_TILE;
    let tz = i32(wg.x / tilesX) * EXCITE_TILE;
    let wraps = sim.layout0.z == 1u;
    for (var t = li; t < 144u; t = t + 64u) {
        var ii = tx + i32(t % 12u) - 2;
        var kk = tz + i32(t / 12u) - 2;
        var v = 0.0;
        if (wraps) {
            ii = simWrapAxis(ii, nx);
            kk = simWrapAxis(kk, nz);
            v = src[sim.layout0.x + u32(kk * nx + ii) * 4u + 1u];
        } else if (ii >= 0 && ii < nx && kk >= 0 && kk < nz) {
            v = src[sim.layout0.x + u32(kk * nx + ii) * 4u + 1u];
        }
        exciteR[t] = v;
    }
    workgroupBarrier();
    let lx = i32(li % 8u);
    let lz = i32(li / 8u);
    let c = vec3<i32>(tx + lx, 0, tz + lz);
    if (c.x >= nx || c.z >= nz) {
        return;
    }
    let base = simBase(c);
    let u = src[base];
    let r = src[base + 1u];
    let e = src[base + 2u];
    let w = src[base + 3u];
    let dt = sim.bounds0.w;
    let threshold = sim.excite0.x;
    let coupling = sim.excite0.y;
    let invSpeed = 1.0 / sim.excite0.z;
    let riseRate = sim.excite0.w;
    let tau = sim.excite1.y;
    let p = simCellCenter(c);
    var stimulus = 0.0;
    if (sim.slots.x >= 0) {
        stimulus = sim.params0.x * max(0.0, fieldScalar(sim.slots.x, p));
    }
    var conduct = 1.0;
    let conductivitySlot = bitcast<i32>(sim.exciteSlots.x);
    if (conductivitySlot >= 0) {
        conduct = max(0.0, fieldScalar(conductivitySlot, p));
    }
    let epoch = fieldBlock.pad0 / max(sim.exciteSlots.y, 1u);
    let cell = u32(c.z) * sim.res.x + u32(c.x);
    let jitter = 1.0 + sim.excite2.y * (simUnit(simHash(cell, epoch, sim.exciteSlots.z)) * 2.0 - 1.0);
    let h = simCellSize();
    var best = -1.0;
    for (var dz = -2; dz <= 2; dz = dz + 1) {
        for (var dx = -2; dx <= 2; dx = dx + 1) {
            let d2 = dx * dx + dz * dz;
            if (d2 == 0 || d2 > 5) {
                continue;
            }
            let rj = exciteR[u32((lz + 2 + dz) * EXCITE_SPAN + lx + 2 + dx)];
            if (rj <= 0.0) {
                continue;
            }
            let ageJ = -tau * log(rj);
            let distance = sqrt(f32(dx * dx) * h.x * h.x + f32(dz * dz) * h.z * h.z);
            let arrived = ageJ + dt - distance * invSpeed * jitter;
            if (arrived >= 0.0 && arrived < 2.0 * dt) {
                best = max(best, arrived);
            }
        }
    }
    var age = 1e30;
    if (r > 0.0) {
        age = -tau * log(r);
    }
    let ageNext = age + dt;
    let front = best >= 0.0 && ageNext > best + EXCITE_SAME_FRONT;
    let drive = stimulus + select(0.0, coupling * conduct, front);
    let fire = drive > threshold * (1.0 + sim.excite1.z * r);
    var rNew = r * exp(-dt / tau);
    var ageNow = ageNext;
    if (fire) {
        ageNow = select(0.0, best, front);
        rNew = exp(-ageNow / tau);
    }
    var uNew = u * exp(-dt / sim.excite1.x);
    if (ageNow - dt < 1.0 / riseRate) {
        uNew = max(u, min(1.0, riseRate * ageNow));
    }
    if (sim.excite2.z > 0.0) {
        uNew = min(uNew, sim.excite2.z);
    }
    let eNew = e + (uNew - e) * (1.0 - exp(-dt / sim.excite1.w));
    let wNew = w + (uNew - w) * (1.0 - exp(-dt / sim.excite2.x));
    dst[base] = exciteFlush(uNew);
    dst[base + 1u] = exciteFlush(rNew);
    dst[base + 2u] = exciteFlush(eNew);
    dst[base + 3u] = exciteFlush(wNew);
}

// ---- oscillators (ADR-1450) ----------------------------------------------------------------------
// A plane of coupled phase oscillators; a cell is (cos theta, sin theta, R, activity). The CPU twin is
// oscKick / oscCouple in spatial/grid_field.cpp, operation for operation.

const OSC_OMEGA_A: u32 = 0x6f736331u;
const OSC_OMEGA_B: u32 = 0x6f736332u;
const OSC_POPULATION: u32 = 0x706f7031u;
const OSC_LINK: u32 = 0x6c6e6b00u;
const OSC_NOISE: u32 = 0x9e3779b9u;

fn oscPopulation(cell: u32) -> bool {
    return sim.excite1.z > 0.0 && simUnit(simHash(cell, OSC_POPULATION, sim.exciteSlots.z)) < sim.excite1.z;
}

fn oscOmega(cell: u32) -> f32 {
    let u = simUnit(simHash(cell, OSC_OMEGA_A, sim.exciteSlots.z)) + simUnit(simHash(cell, OSC_OMEGA_B, sim.exciteSlots.z)) - 1.0;
    return sim.excite0.x + sim.excite0.y * u + select(0.0, sim.excite1.w, oscPopulation(cell));
}

fn oscSubDt() -> f32 {
    return sim.bounds0.w * sim.excite2.w;
}

// Injection kicks, the frequency field's phase advance and phase noise, once per sub-step.
@compute @workgroup_size(64)
fn cs_osc_kick(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x;
    if (i >= simCells()) {
        return;
    }
    let c = simCoords(i);
    let base = simBase(c);
    let cell = u32(c.z) * sim.res.x + u32(c.x);
    let p = simCellCenter(c);
    let dtSub = oscSubDt();
    var kick = 0.0;
    if (sim.slots.x >= 0) {
        kick = sim.params0.x * max(0.0, fieldScalar(sim.slots.x, p)) * dtSub;
    }
    var advance = 0.0;
    let freqSlot = bitcast<i32>(sim.exciteSlots.y);
    if (freqSlot >= 0) {
        advance = SIM_TWO_PI * fieldScalar(freqSlot, p) * dtSub;
    }
    var jitter = 0.0;
    if (sim.excite2.y > 0.0) {
        let amp = sim.excite2.y * sqrt(dtSub) * 1.7320508;
        jitter = amp * (simUnit(simHash(cell, fieldBlock.pad0, sim.exciteSlots.z ^ OSC_NOISE)) * 2.0 - 1.0);
    }
    let d = kick + advance + jitter;
    let cs = src[base];
    let sn = src[base + 1u];
    dst[base + 2u] = src[base + 2u];
    if (d == 0.0) {
        dst[base] = cs;
        dst[base + 1u] = sn;
        dst[base + 3u] = src[base + 3u];
        return;
    }
    let theta = atan2(sn, cs) + d;
    dst[base] = cos(theta);
    dst[base + 1u] = sin(theta);
    dst[base + 3u] = min(src[base + 3u] + abs(kick), 4.0);
}

struct OscSum {
    c: f32,
    s: f32,
    w: f32,
    wx: f32,
};

fn oscGather(acc: OscSum, ii: i32, kk: i32, w: f32, pop: bool) -> OscSum {
    var out = acc;
    let nx = i32(sim.res.x);
    let nz = i32(sim.res.z);
    var a = ii;
    var b = kk;
    if (sim.layout0.z == 1u) {
        a = simWrapAxis(a, nx);
        b = simWrapAxis(b, nz);
    } else if (a < 0 || a >= nx || b < 0 || b >= nz) {
        return out;
    }
    let other = u32(b) * sim.res.x + u32(a);
    let x = select(sim.excite2.x, 1.0, oscPopulation(other) == pop);
    let ob = simBase(vec3<i32>(a, 0, b));
    out.c = out.c + w * x * src[ob];
    out.s = out.s + w * x * src[ob + 1u];
    out.w = out.w + w;
    out.wx = out.wx + w * x;
    return out;
}

// One of the sub-step's `iterations` coupling passes (Kuramoto-Sakaguchi over the disk and the links).
@compute @workgroup_size(64)
fn cs_oscillate(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x;
    if (i >= simCells()) {
        return;
    }
    let c = simCoords(i);
    let base = simBase(c);
    let cell = u32(c.z) * sim.res.x + u32(c.x);
    let packed = sim.exciteSlots.w;
    let r = clamp(i32(packed & 0xffu), 1, 4);
    let links = clamp(i32((packed >> 8u) & 0xffu), 0, 4);
    let iterations = max(i32((packed >> 16u) & 0xffu), 1);
    let dtIt = oscSubDt() / f32(iterations);
    let sigma = 0.6 * f32(r);
    let inv2s2 = 1.0 / (2.0 * sigma * sigma);
    let pop = oscPopulation(cell);
    var acc = OscSum(0.0, 0.0, 0.0, 0.0);
    // exp(-(dx^2 + dz^2) / 2s^2) = g[|dx|] g[|dz|]: five exponentials a cell instead of one per neighbour
    var g: array<f32, 5>;
    for (var k = 0; k <= r; k = k + 1) {
        g[k] = exp(-f32(k * k) * inv2s2);
    }
    for (var dz = -r; dz <= r; dz = dz + 1) {
        for (var dx = -r; dx <= r; dx = dx + 1) {
            let d2 = dx * dx + dz * dz;
            if (d2 == 0 || d2 > r * r + r) {
                continue;
            }
            acc = oscGather(acc, c.x + dx, c.z + dz, g[abs(dx)] * g[abs(dz)], pop);
        }
    }
    let range = max(1, i32(sim.excite1.x));
    let span = f32(2 * range + 1);
    let linkW = sim.excite1.y * exp(-inv2s2);
    for (var l = 0; l < links; l = l + 1) {
        let lu = u32(l);
        let ox = min(i32(simUnit(simHash(cell, OSC_LINK + 2u * lu, sim.exciteSlots.z)) * span), 2 * range) - range;
        let oz = min(i32(simUnit(simHash(cell, OSC_LINK + 2u * lu + 1u, sim.exciteSlots.z)) * span), 2 * range) - range;
        if (ox == 0 && oz == 0) {
            continue;
        }
        acc = oscGather(acc, c.x + ox, c.z + oz, linkW, pop);
    }
    var m = 1.0;
    let maskSlot = bitcast<i32>(sim.exciteSlots.x);
    if (maskSlot >= 0) {
        m = max(0.0, fieldScalar(maskSlot, simCellCenter(c)));
    }
    let ci = src[base];
    let si = src[base + 1u];
    let theta = atan2(si, ci);
    let ca = cos(theta + sim.excite0.z);
    let sa = sin(theta + sim.excite0.z);
    let k = sim.excite0.w;
    var torque = 0.0;
    if (acc.w > 0.0) {
        torque = k * m * (acc.s * ca - acc.c * sa) / acc.w;
    }
    let next = theta + dtIt * (SIM_TWO_PI * oscOmega(cell) + torque);
    var rLocal = 0.0;
    if (acc.wx > 0.0) {
        rLocal = sqrt(acc.c * acc.c + acc.s * acc.s) / acc.wx;
    }
    var activity = 0.0;
    if (acc.wx > 0.0) {
        activity = max(4.0 * (1.0 - (acc.c * ci + acc.s * si) / acc.wx), 0.0);
    }
    let gain = 1.0 - exp(-dtIt / sim.excite2.z);
    let rOld = src[base + 2u];
    let aOld = src[base + 3u];
    dst[base] = cos(next);
    dst[base + 1u] = sin(next);
    dst[base + 2u] = rOld + (min(rLocal, 1.0) - rOld) * gain;
    dst[base + 3u] = aOld + (min(activity, 4.0) - aOld) * gain;
}
