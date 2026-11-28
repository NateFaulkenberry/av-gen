# ADR-2233: a lab frame is the same frame through every public headless path

- Status: Accepted (2026-11-27), eng/115-labs-2 (Parallel Engine Programme, Agent 4; Stage A report §3.6, §3.8)
- Code:
  - `tools/labs/run.py`: `paths`, `gate`, `SET_R`, `SET_R_NOISE`;
  - `tools/picture_check.py`: `capture --labs`.
- Tests: `tests/rendering/test_headless_paths_gpu.cpp` (`[gpu][headless-paths]`)

## Context

A lab case can be reproduced through several doors:
- `avgen --render`, the CLI's render job, which seeks;
- `render.capture` / `render.start` on an engine host, which plays from 0 by default and seeks on request;
- the live profile, at live quality levels;
- the headless capture loop, which uses the editor's renderer (ADR-2168).

A defect found through one door and checked through another is only the same defect if the frames agree.
Nothing tested whether they did. The headless bind-group bug (Stage A §5) lived in the one path no test ran.

## Decision

1. **The GPU suite asserts, for each lab's first environment at a case time:**
   - the CLI path and the API's seek give equal frame hashes;
   - the API's play gives the same hash as well, so **a lab fixture's frame does not depend on how the engine
     reached the time**;
   - two fresh engines agree;
   - a later time differs (the control).

   This covers crowd e01 and integration e01 (`[generated]`: the latter needs the groove).
2. **A fixture that fails seek = play is not a lab fixture.** It is fixed, or the runner plays it from 0, and the
   case says so. It is never tolerated quietly.
3. **The live paths are a different image by design.** They are not in the equality: `run.py paths` runs the real
   binary through the CLI, `avgen call` (seek and play) and `--live-profile --mode headless --quality low`. It
   requires that:
   - the offline paths agree byte for byte;
   - the live path exits 0 with no wgpu validation error.
4. **Set R is the Stage C merge gate.**
   - `run.py gate --ref <main's avgen>` renders Neon Dreams (three ranges), Liminal, Cel Dream and the Audio Response
     Lab at 960x540 and 30 fps with both binaries, and reports IDENTICAL or DIFFERENT per scene.
   - A generated scene that is absent is NOT RUN. It is never a pass.
   - `SET_R_NOISE` is the noise-floor set for `run.py noise`.
5. **`picture_check.py capture --labs <keys>`** captures one frame per runnable case through `--lab-case`, into the
   local store, for cross-commit comparison.

## Consequences

- Until ADR-2206 lands, the API cannot name a camera, so path parity is checked on the film camera. The CLI arm of
  `run.py paths` uses the case's flags without its camera.
