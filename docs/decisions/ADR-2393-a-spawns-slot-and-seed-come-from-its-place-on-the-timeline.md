# ADR-2393: A particle's slot, seed and draw order come from its spawn's place on the timeline

- **Status:** Accepted (2026-12-07), `eng/r5-spawn-seeding`. Programme 115 raster item R5, option B2 of
  `11-stage-b/02-volumetrics/14-r5-spawn-seeding/PLAN.md`, approved with the coordinator's conditions of 2026-12-01
  and the ruling of 2026-12-07 below. Owner approval of the before/after stills is required before it merges.
- **Amends:** ADR-015 (the pool and its compaction), ADR-360 (the spawn key), ADR-2235 part 2 (the seam warning and the
  statistical tier).
- **Code:**
  - `scene::particleEmitCount`, `scene::SpawnLedger`, `scene::particleRingBudgetWarning`, `scene::particlePoolCapacity`
    (`src/scene/particles.{hpp,cpp}`).
  - `cs_emit` (`shaders/particles.wgsl`) and `ParticleRenderer::update` / `setSpawnBase` / `spawnsWithheld`
    (`src/rendering/particle_renderer.{hpp,cpp}`).
  - `RenderJob::applySpawnBase`, `particlePreRoll`, `RenderProgress::particleSpawnsWithheld` (`src/app/render_job.{hpp,cpp}`).
  - `Engine::routeReplaysOnSeek` (`src/app/engine.{hpp,cpp}`).
- **Tests (`[adr2393]`):** `tests/unit/test_particles.cpp`; `tests/rendering/test_particle_preroll_gpu.cpp`;
  `tests/rendering/test_particle_lab_gpu.cpp`.

## Problem

A spawn took the i-th free slot of the previous frame's compaction (ADR-015), and its randomness hashed that slot. Which
slot a spawn got therefore depended on the pool's whole history, and so did the draw order (`aliveList` is in slot order).
A range render matched a render from 0 only where the pool was provably empty at the pre-roll's start (ADR-2235). A
standing rate or a route was only statistically equal, and its particles jumped at a chunk seam.

## Decision

1. **The seed is the spawn's identity.** `cs_emit` hashes (system seed, the frame's timeline nonce, k), k being the spawn's
   index among that frame's spawns, not the pool slot.
2. **The pool is a ring in birth order.** Spawn k of a frame takes slot `(S + k) mod capacity`, S being the system's
   cumulative spawn count since the song began. The alive list stays in slot order, which is birth order rotated at the
   ring's head; the dead list is still written but emission no longer reads it. No system sorts back to front; if one ever
   does, its ties break on the spawn id.
3. **One emitCount path.** `scene::particleEmitCount(system, t, dt, rateScale)` is the only spelling of the owed-spawns
   arithmetic (ADR-360's `floor(rate t) - floor(rate (t - dt))`, plus the burst, clamped to the capacity). The GPU emit path
   and the CPU prefix sum both call it.
4. **S is computed on the CPU for a range.** `RenderJob::applySpawnBase` plays the engine from 0 to the pre-roll's start with
   no rendering (tracks, routes, beats: everything `Engine::update` applies to a rate or a burst), sums the same emit
   count per system, and hands the ledgers to the particle renderer, which adopts each the first time its system is
   stepped. It runs for every range that starts after 0, with or without a pre-roll.
   - **The first-tick rule.** A clock's first tick has dt = 0: a rate owes nothing, a burst is emitted. The pass counts
     frame 0 at dt = 0 as a render from 0 does, and its last frame (the pre-roll's first) as the film's frame minus what the
     dt = 0 tick will itself add, so S after that tick is the film's. A range's pre-roll never starts on an emitting frame
     for the track-driven systems (`settleStart`, unchanged).
5. **The pre-roll** is one lifetime and one frame for every system whose spawns the CPU can count, so a particle born on the
   pre-roll's own first tick is long dead at the start. Track-driven systems keep the walk-back of ADR-2235.
6. **What stays statistical, and keeps the seam warning:** a scatter-anchored swarm (its spawn count depends on the
   camera, which the CPU pass cannot know), a system with the live distance cull, and a system driven by a route the seek's
   replay cannot rebuild (`Engine::routeReplaysOnSeek`: a control, entity, envelope or random source; ADR-2239 rebuilds the
   pure-in-time ones).

## Coordinator ruling, 2026-12-07: overflow withholds the newest (supersedes condition 1's "oldest die early")

The approved plan let the ring overwrite the oldest live particle once more than `capacity` spawns fell within one
`lifetimeMax`. R5's first build showed that this breaks a scene idiom the plan did not consider:

- **Fill-once pools.** A standing `burst` equal to the capacity with a lifetime longer than the film. Today frame 0 fills
  the pool and later frames emit nothing, because no slot is free. With an overwriting ring every frame respawns every
  slot at the emitter with a new seed. Scenes: Astral Forge `latent-entity` (matter 400k), `compare-t01-face` (matter 2M,
  features 360k, dust 250k, tendons 320k), `compare-t02-metal`; Strange Attractor `strange-attractor-ocean` (fish schools,
  burst = capacity, lifetime 32 s). The weather scenes' immortal wrapping pools (rain-fall, rain-near, rain-mist) are the same.
- **Over-budget systems.** About 40 systems in `examples/` have standing rate x lifetimeMax (+ burst) over their capacity
  (weather, constellation, tide, liminal, the lab's `saturated`). "Oldest dies early" would shorten their plumes and rain.

**The rule.** A frame emits `min(owed, capacity - the spawns born within the last lifetimeMax)` and the rest are
*withheld*: the newest are not born, as they were when the pool was full. The count of spawns born in the window is a
function of the same ledger (and the same `particleEmitCount`) S comes from, so it is a pure function of the timeline and a
range that is handed the ledger agrees with a render from 0. Slots stay `(S + k) mod capacity`; seeds stay on k. A ring slot
is therefore only reused when its previous occupant is dead by age.

- Fill-once pools behave as before (window = capacity, so nothing is emitted again). Pools within budget are unchanged.
- Overflow stays "newest not born" (the Particle VFX Lab's `saturated` now differs from main only in seeds and slots).
- **The budget warning stays:** `particleRingBudgetWarning` warns by system name, at scene load and at job start (so in the
  render's warnings), and never refuses. The job logs each system's withheld count and `RenderProgress::particleSpawnsWithheld`
  reports the total.

**The trade-off, accepted and recorded.** A slot is freed only by age. A particle that dies early (collision, a kill field,
a spawn the emit mask kills at birth) holds its slot until `lifetimeMax`, where the dead-list clamp reused it at once. For a
pool that is over budget this can lower emission against main, and a fill-once pool with a kill field will not refill. No
owner scene has a fill-once pool with a kill field or collision. The over-budget scenes with an emit mask do
(`weather-front` front-rain and front-dust, `dust-motes` motes-shaft): their before/after stills are in the owner set.

## Consequences

- Every particle render changes (different seeds and slots, the same distributions). Scenes without particles are
  byte-identical (the gate's md5s). The owner judges the before/after stills.
- A range render's particles are a render from 0's, bit for bit, for standing rates, routes and bursts, across an
  overflowing window too.
- The seam warning now names only scatter-anchored swarms and non-replayable routes, and ADR-2235's statistical tier
  shrinks to them.
- Cost: one engine pass over the frames before a range (CPU only), once per range start. Per-frame GPU cost is unchanged.

## Measured (gate, 2026-12-07/08)

- Per-frame GPU cost, median of three runs: Neon Dreams at 29 s 136.5 ms before and 138.9 after; at 45 s 244.3 and 244.8; Particle VFX
  Lab 3.49 and 3.46. Unchanged within the run-to-run spread. Rainbow World live: p50 16.6 ms, no missed deadline, both sides.
- Range-start CPU cost on Neon Dreams: the CPU pass runs the whole `Engine::update` per frame, about 21 ms a frame on this scene, so it
  costs 5.5 s for a range at 20 s, 15.5 s at 32.5 s and 34 s at 59 s (frames 0..start). The plan estimated 0.2-1.8 s; that assumed a
  parameter evaluation, not an engine update. It is paid once per range render and grows with the start time. A cheaper pass (evaluate
  only the particle systems' rate and burst targets) is possible and is not built here.
- Neon Dreams loads with no particle budget warning and withholds 0 spawns in every range measured.
- Identity: Liminal and the Audio Response Lab are byte-identical to main; Cel Dream has particles, so it differs from main, and its
  range equals its own full render byte for byte.

## Amendment: the range-start pass evaluates the drivers, not the whole update (2026-12-08)

The first build counted the spawns before a range by playing `Engine::update` from 0 to the start with no rendering. That was exact and
slow: about 21 ms a frame on Neon Dreams, so 34 to 39 s for a range at 59 s, more than doubling a range render's wall time. The owner
asked for a cheaper pass that keeps the guarantee (a range equals the render from 0, byte for byte).

- `Engine::updateDrivers` is `update` up to and including the routes and the palette: the audio and stems, the control hub, the time
  signals, the cues, the sources, the scene states, the timeline's tracks, and `applyRoutes` with its chain states. It then clears the
  bus's events and stops. It skips the spatial fields, the entity and staging signals, the behaviours, the effects, the flatten, the camera
  and the shader layers, and the tile and crowd motion. `update` and `updateDrivers` are one function (`updateImpl`) with an early
  exit, so the two cannot drift.
- `Composition::particleSystemAtFinals(index)` gives a system as the frame's finals leave it: its rest, `applyParticleParameters`, and
  enabled only while its node and its ancestors are visible, which is what the flatten does. The pass reads the spawn count's inputs
  (rate, burst, lifetime, enabled) from that.
- It is used only where nothing the skipped half writes can reach those parameters (`Engine::particleDriversAreLight`). The pass
  falls back to the full update, and logs why, when:
  - a system is not a top-level particle node's (a nested composition's);
  - the scene has a camera journey of more than one chapter (node visibility reads the camera, which only a full update places);
  - an enabled route targets a particle system or a node's visibility and its source is not a function of time (a control, an entity, a
    random source), or the scene has spatial fields (a field scales a route's depth).
  A route on an LFO, an envelope-free pure source, the audio analysis or a stem stays on the fast path. `AVGEN_SPAWN_BASE_FULL=1` forces the
  full update (the measurement arm).
- The fallback is per range render, not per system: if any system needs the full update, the whole pass is the full update.

Measured on Neon Dreams, on the final tree (1920x1080, a one-frame range, two runs each). "Pass" is the spawn pass's own time; "wall" is the
whole render of that one frame. Wall before is main with the settle fix and without R5 (the first gate's numbers).

| Range at | Pass: drivers-only | Pass: full update | Wall before R5 | Wall after (drivers-only) |
|---|---|---|---|---|
| 20.0 s | 0.22-0.26 s | 5.4-6.6 s | 47-56 s | 47-73 s |
| 32.5 s | 0.58 s | 15.4-15.5 s | 35-38 s | 35.3-35.6 s |
| 58.97 s | 1.19 s | 30.3-32.2 s | 39 s | 39.8 s |

The two passes leave the same spawn counts (4,528, 26,850 and 67,017) and the same rendered frame, byte for byte, in every range, so the cost of the
range-start pass is now within the run-to-run spread of a range render (the 47 and 73 s at 20 s are the same render under different machine load).
The first build's figure above (34 s at 59 s) is the full-update column.

What a range equals the render from 0 for, on the final tree, byte for byte: Cel Dream (10 s to 12 s), the Particle VFX Lab, the Astral Forge latent
entity and the rain scene. Neon Dreams' pixels differ from its full render by at most one level in 0.02 to 0.2 percent of the pixels, the cloud history's
convergence ADR-2235 documents; the spawn ring itself is the same (the S tests).
