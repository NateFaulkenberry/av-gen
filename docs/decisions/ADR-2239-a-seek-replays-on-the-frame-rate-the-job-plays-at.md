# ADR-2239: a seek replays on the frame rate the job plays at

- Status: Accepted (2026-12-02), eng/115-route-seek (Parallel Engine Programme, Agent 4; option (a), the coordinator's
  ruling; 113 reviews the engine commit). Evidence:
  `~/Desktop/av-gen-review/115-parallel-engine/11-stage-b/04-test-labs/06-e01-diagnosis/` and `09-route-seek/`
- Code: `app/engine.{hpp,cpp}` (`Engine::setSeekFrameRate`, `seekStep_`, `seekSeconds`, `ReplaySignals::runTo`),
  `app/render_job.cpp` (the job sets its fps before its first seek), `scene/composition.cpp` (a comment)
- Tests: `tests/integration/test_route_seek.cpp` (`[adr2239]`), `tests/rendering/test_headless_paths_gpu.cpp`
  (`[adr2239]`; the integration lab's e01 play-vs-seek case un-hidden)

## Context

A render that starts mid-film must deliver the frames a render from 0 would have. With AO stateless (ADR-2218), the
Integration Lab's e01 still missed by up to an LSB on the fog for 48 frames after a mid-film range's first frame. The
bisect: only the `audio.bass -> scene/volumeDensity` route (attack 20 / decay 400 ms) differed; the beat routes (attack
0) and everything else were exact; `AVGEN_NO_CONTROL_REPLAY` changed nothing; at `--fps 60` the range was bit-exact.

A seek replays the pipeline, the routes' chains (ADR-901) and the entities (ADR-671/700) from zero on a fixed 60 Hz grid.
A chain integrates per step and a body steps at the frame's dt, so a replay on 60 Hz ahead of a play at 30 or 24 fps
lands somewhere that play never was. ADR-1801's control replay already stepped on the render's fps; ADR-901's did not.

## Decision

1. **The engine has a seek grid**, `seekStep_`, 1/60 by default. `Engine::setSeekFrameRate(fps)` sets it (a rate that is
   not positive and finite is ignored).
2. **`seekSeconds` replays on it**: the entity replay's step (`seekWithDirector`), the staging step a landing carries,
   and `ReplaySignals::runTo` when there is no entity replay to ride, its instants spelled as `EntityWorld::seekExact`
   spells them (k / rate for an integral rate, k * dt otherwise). Changing the grid drops the replay's checkpoints
   (seekExact keys them on the step).
3. **A render job sets it** to its own `settings_.fps` before the warm-up and its first seek: `--render`, `--queue`, the
   API's jobs, the Render panel's jobs and `--hybrid` all run through `RenderJob`, each on its own engine.
4. **Nothing else changes.** The `ReplaySignals` interface (`begin`, `reset`, `build(now, dt)` with the caller's dt,
   `replays(route)`) is as it was; the crowd seeks on its own fixed 1/60 grid (ADR-2225) and its recorder (ADR-1998's,
   generalised in B3b) keeps 1/60 on purpose, since the crowd's inputs are frame-rate-free.

## Consequences

- A range render lands its routes, its signal pipeline and its entities where a render from 0 at the same fps has them.
  A render from 0 does not change (its only seek is to 0, where no step is taken).
- **The editor and live keep 60 Hz.** No one sets the grid on their engines. The editor plays at the display's rate
  (about 60 Hz, variable), so a 60 Hz replay is the nearest grid to its own play and a scrub there was never bit-exact
  with a variable-rate play; live mode has no seek replay (its signals are not replayed). Their behaviour is unchanged.
- Seeking at 24 fps steps fewer times than at 60 Hz, so a render job's seek is cheaper, not dearer.
- **A private engine that is given a frame rate sets it too** (added 2026-12-24): `render.probe`, `render.coverage` and
  `trace_sequence`. `render.probe` said "exactly as a render's frame there is evaluated" and at 24 was not (`[probe][adr2239]`).
- **Not covered:** `director_stills` and `directing_record` have no frame rate of their own; they step and seek at 60.
