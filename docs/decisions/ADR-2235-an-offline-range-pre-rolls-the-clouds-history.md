# ADR-2235: An offline range render pre-rolls the clouds' history and the particles alive at its start

- **Status:** Accepted (2026-12-01).
  - Programme 115 raster item R4, options A (part 1, `eng/115-r4-cloud-preroll`) and E (part 2,
    `eng/115-r4-fireworks-preroll`, stacked on part 1). Agent 2.
  - The coordinator approved A and E. They are one decision, in one function, under this number. B and D are not
    pursued. F (the constant residual) goes to Agent 4.
- **Amends:** ADR-1932 (the render job's temporal pre-roll), which covered only the scene's feedback ring.
- **Amended by:** ADR-2393 (R5), which makes the continuous emitters of part 2 exact. The "documented gap" and the seam
  warning below describe the state before it; what remains of them is in ADR-2393's Consequences.
- **Code:**
  - `scene::Clouds::historyPreRollFrames()` (`src/scene/clouds.{hpp,cpp}`).
  - `app::RenderJob::temporalPreRoll()` and `app::particlePreRollFrames()` (`src/app/render_job.{hpp,cpp}`).
  - `RenderSettings::preRoll`, `--no-pre-roll`, and `preRoll` on `render.start` and `render.capture`: the opt-out.
  - `RenderProgress::preRoll*`, and `preRoll` in the job result.
- **Tests (`[adr2235]`):**
  - `tests/rendering/test_cloud_preroll_gpu.cpp`;
  - `tests/rendering/test_particle_preroll_gpu.cpp`;
  - `tests/rendering/test_headless_paths_gpu.cpp`: the job result records the pre-roll, or `preRoll: "skipped"`.
- **Evidence:** `11-stage-b/02-volumetrics/08-r4-cloud-particle-history/VERDICT.md`.

## Problem

**The defect.** The clouds' resolve (`shaders/clouds_resolve.wgsl`) blends each frame's jittered march into an
accumulated history. The blend weight is `clouds.temporal`, 0.85 by default, with ADR-2111's variance clip. A range
render that started mid-film began with no history. Its first frames were therefore one jittered march each: noisier
clouds than the same frames in a render from 0.

**The measurement.** On Neon Dreams' reveal, a one-frame range compared with the full render:
- differed in 78% of pixels, with an MAE of 9.7;
- with the clouds' history off, the MAE fell to 5.35. The clouds were about half of the difference.

A 5-second head start removed the cloud difference completely, because 0.85^150 is effectively zero.

**Why R3's fix doesn't apply.** Making the clouds stateless offline, as R3 did for AO, would need roughly 6× the
march to match the converged noise. The clouds are about 60% of Neon Dreams' offline frame (280–320 ms). The owner's
no-slowdown rule excludes that.

## Decision

1. **The render job plays the clouds' history in before a range.**
   - `temporalPreRoll()` plays max(ring, clouds) frames before a range that starts after 0.
   - "ring" is ADR-1932's ring layers × capture stride.
   - "clouds" is `Clouds::historyPreRollFrames()`, the smallest N for which temporal^N < 1/1024:
     - the renderer's clamp of the weight to 0.97 applies here too;
     - 43 frames at 0.85;
     - 0 when the clouds are inactive or carry no history.
2. **What the frames buy.** After the pre-roll the history differs from a render-from-0's by at most a quarter of an
   8-bit level. The same frames also give motion blur its previous camera, so the range's first frame is no longer
   drawn as a cut (ADR-912).
3. **"Within 1 level" is the accepted standard for the clouds' contribution.**
   - An exponential blend is never bit-exact after a finite pre-roll.
   - The coordinator accepted 1 level as the standard. It is not a look change.
   - The test asserts that bound explicitly, and for the clouds only.
   - The same sky with the history off must still match the full render exactly. Everything else in a range-vs-full
     comparison stays exact.


## Part 2 (R4 E): the particles alive at the start

**The defect.**
- Neon Dreams' fireworks are one-frame `burst`s on timeline tracks.
- A range starting after a burst had none of its sparks. The ADR-360 pool warm-up does not help: it re-runs the
  simulation against the arriving frame's scene and never re-evaluates the timeline, so a burst before the start is
  never emitted. `--particle-warmup 240` left the reveal's frame byte-identical.
- With the fireworks off, the one-frame range's MAE fell from 9.7 to 4.69: the other half of the difference.

**Decision.** The pre-roll is max(ring, clouds, particles). The particle term is `particlePreRollFrames(engine, start,
fps)`, computed per scene:
- It is the longest `lifetimeMax`, in frames, among systems that can have live particles at the start.
- A system counts when:
  - it is a continuous emitter (`spawnRate` > 0, or a standing `burst`); or
  - a timeline key or value on its `burst` or `spawnRate` falls in [start − lifetime, start); or
  - a modulation route drives one of them. A route is not a function of time this can read, so it counts as live
    rather than being guessed at.
- A scene with no such system pays nothing. A scene whose bursts are all older than their lifetime pays nothing.

**Why the real frames.** The pre-roll renders the frames themselves, engine and renderer together, with the timeline
evaluated per frame. The bursts are therefore emitted exactly as in a render from 0.

**What is exact, and the documented gap** (coordinator ruling, option a). A particle's randomness hashes (slot,
timeline nonce, seed), and a spawn takes the lowest free slot of the previous frame's compaction (ADR-015). Which slot
it gets therefore depends on the pool's whole history.

- **The pre-roll starts where the timeline proves the pool was empty** (orchestrator ruling). From one lifetime
  before the start, it walks back: while an emission (a timeline key or frame value above 0 on the system's `burst` or
  `spawnRate`) falls in the lifetime before the candidate start, the candidate moves back to the earliest such
  emission. Once the lifetime before the candidate is clear, the pool was empty there in a render from 0 as well, and
  every particle from that point on is byte-exact.
  - This covers burst systems, and intermittent emitters such as Neon Dreams' rockets: a rate run is pre-rolled back to
    its start, provided the lifetime before the run was clear.
  - **The pre-roll's first frame must be one no exact-tier system emits on.** This holds whichever term set the start:
    the ring, the clouds, or a particle lifetime. A clock's first tick has dt = 0, which has two effects on that frame:
    - a spawn rate owes nothing on it (`floor(rate*t) - floor(rate*(t - 0))`);
    - a burst is born without its first step of motion.

    A render from 0 has neither problem on that frame. So `ParticlePreRoll::settleStart` steps the start back one frame
    at a time while an exact system emits on it, or while one's pool is not provably empty before it, until neither
    moves it. A start that reaches 0 is a render from 0. Found by the intermittent-emitter test in E2's gate; made
    general on the orchestrator's ruling.
  - **The reference behaviour at t = 0.** A render's own first frame, at t = 0, also has dt = 0:
    - a rate owes nothing there, as `floor(rate*0)` is 0 either way;
    - a burst keyed at 0 is born on that frame without its first step of motion.

    That is how the film is, and a range that pre-rolls back to 0 *is* that render, so ranges match it. They do not
    "fix" it.
  - The reveal at 58.9667 s pre-rolls `fw10_rocket` back to one frame before 57.92 s, its run's start (settleStart): 33 frames,
    against 21 for one lifetime.
- **What cannot be proven stays statistical,** plays one lifetime, and is named in the seam warning (*before ADR-2393;
  since it, only a scatter-anchored swarm and a system on a route the seek's replay cannot rebuild stay here*):
  - a standing rate or burst that no track drives;
  - a route on either;
  - a track that is beat-timed, looped, or not Replace;
  - a walk that reaches 0, meaning a system emitting since the song began.
- **The unprovable emitters are not bit-exact under any finite pre-roll.** In a render from 0, older particles still
  hold slots when the window opens. They match statistically, with the same alive count, coverage and brightness. The test
  bounds them at mean luminance within 1.5% and lit pixels within 6%.
- **The seam warning.** When a range starting after 0 has continuous emitters live at its start, the job warns
  `continuous particle systems are not seam-exact: <names>`. The warning is in the log, in the job result's
  `warnings`, and in `RenderProgress::seamWarning`. At the seam between two chunks, those particles jump.
- **The real fix** is to seed a particle from its spawn rather than its slot (option b). That is its own engine item:
  every particle render's output changes, and the owner checks the look. *Done in ADR-2393.*

**The opt-out.**
- Ways to request it: `RenderSettings::preRoll` false, CLI `--no-pre-roll`, or `preRoll: false` on `render.start`
  and `render.capture`.
- It skips the whole seek pre-roll, as a quick preview.
- It is never silent:
  - the log says SKIPPED;
  - the job result's `preRoll` is `"skipped"`;
  - otherwise the result carries `{frames, seconds}`.

**Cost.** Measured in the E gate on Neon Dreams, the pre-roll's own time per range start:

| View | Pre-roll frames | 1080p | 4K |
|---|---|---|---|
| establish (20.0 s) | 312 | 121 s | 362 s |
| quay (32.5 s) | 161 | 46 s | 134 s |
| reveal (58.97 s) | 133 | 53 s | 188 s |

- The settle step makes establish the long one. Its run walks back to 9.6 s.
- The clouds alone (part 1) are 43 frames.
- Scenes without particles alive at the start pay nothing.
- Per-frame cost is unchanged.

**The render clock runs on the film's frame grid.** The rocket's range needed the clock to read the timeline at a
render from 0's instants. That is its own decision, ADR-2383: `frameInstant`, which `FixedStepClock` and
`FrameRange::timeOf` share.

**The discarded-frame throttle.**
- The problem: a discarded frame has no readback to hold the CPU back. A 43-frame pre-roll queued all of its frames
  on the GPU at once, and the range's first readback waited behind them past its 10 s timeout. Neon Dreams at 1080p
  exited 7.
- `RenderJob::renderDiscarded` now keeps at most 2 in flight.
- The pre-roll and the ADR-2159 Play history drain before the range's first frame.
- Tested in the ADR-1932 range test: the peak is 2, none is in flight at the range's first frame, and a cap of 1
  bounds the peak to 1.
- Proven at size by the E gate: 18 of 18 1080p and 12 of 12 4K Neon Dreams range starts exit 0.

**A job and a synchronous render of the same mid-film second now differ wherever the scene has a standing emitter**
(or clouds, or any history the pre-roll fills). The job pre-rolls. These user-facing paths draw the seeked second
without a pre-roll, so their particles are the ADR-360 seek state, which is not the film's:

- the editor viewport after a scrub or seek (the live renderer);
- `avgen --headless --capture` / the benchmark loop with `--range S:` (`Application`, which seeks to the range
  start and plays its frames, then captures the last);
- `--live-capture` and the live profile run (`live_profile_run.cpp`);
- director stills (`director_stills.cpp`), which render a scratch composition at t.

These paths pre-roll and match the film: `--render`, `render.start`, and `render.capture {history: seek}` (all
`RenderJob`). `render.capture {history: play}` renders from 0, so it is the film.

**Tests that compare a job with a seeked render** opt out with `preRoll = false`: the render-job readback, EXR and
composition encode-path tests. The orb scene's sparks are a standing emitter, so a mid-film job pre-rolls them. Those
tests check I/O against a seek, not the pre-roll.

## Consequences

**Cost.** About 43 frames, once per range start. The same applies once per `render.capture {history: seek}`, which
goes through the same pre-roll. On Neon Dreams that is roughly 15–20 s per range or capture. Per-frame cost is
unchanged.

**Byte-identity.** These are unchanged:
- scenes without clouds;
- clouds with `temporal` 0;
- renders that start at 0;
- `history: play` captures.

**Output changes by design.** Every mid-film range of a scene with clouds changes: Neon Dreams' regression ranges do.
The first frames now carry the history a render from 0 had.

**Not covered here.**
- The constant ~0.9% residual from the engine's seek≠play family. That is F, with Agent 4.

**Amendment (settle fix, 2026-12-07): the planner reads a table, not the tracks.**
- `ParticlePreRoll::settleStart` walks the start back one frame at a time. At each step it asked every exact system whether a track emits anywhere in the lifetime before it, by evaluating the track at every frame of that window. The cost was frames walked x lifetime frames x systems x tracks.
- On Neon Dreams mid-song this did not finish: a `--range 45.8:45.8` sat for over an hour in `Track::evaluate`.
- The planner now keeps one emission table per track (`EmissionIndex` in `render_job.cpp`):
  - positive keys are sorted, so a pulse between two samples is still found;
  - frame samples are a lattice of instants (`phase + j * step`), one per phase a window can start on, with a prefix sum of the positive samples;
  - `onFrame`, `within` and `earliest` answer from them, and `particlePreRoll`'s own `earliestEmission` reads the same table.
- The table is built lazily and grown in padded blocks, so a walk of N frames costs O(N x tracks) evaluates, plus O(log keys) per question.
- The answers are the scan's, which `tests/rendering/test_particle_preroll_plan_gpu.cpp` checks against the scan kept as a reference (pulses between samples, on samples, stepped and linear tracks, random tracks, 24/30/60 fps).
- It also checks that a Neon-Dreams-sized plan (88 systems, 3 minutes) settles in under a second.
- One float detail: a window's samples are `phase + j * step`, not the scan's accumulated `x += step`, so the two can differ in the last bit of an instant (about 1e-13 s). That matters only for a key within that distance of a sample, where neither answer is more right.
