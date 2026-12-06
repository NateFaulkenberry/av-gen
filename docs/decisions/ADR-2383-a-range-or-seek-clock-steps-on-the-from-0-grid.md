# ADR-2383: A range or seek clock steps on the from-0 frame grid

- **Status:** Accepted (2026-12-02).
  - Programme 115, found by R4 E's gate and carried on `eng/115-r4-fireworks-preroll`. Agent 2.
  - The coordinator approved it. 113 reviewed `087c4764f` and required one fix, `FrameRange::timeOf` on the same
    helper, which is in.
- **Amends:** ADR-990 (the render's clock steps exactly 1/fps). The step is still exactly 1/fps; what changes is
  which double frame k of a mid-film start is.
- **Code:**
  - `avgen::frameInstant(start, fps, k)` (`src/core/time.{hpp,cpp}`) is the one spelling.
  - `FixedStepClock` steps on it, including frame 0 after `seek` and `restartAt`.
  - `app::FrameRange::timeOf` answers with it (`src/app/frame_range.cpp`).
- **Tests (`[adr2383]`):**
  - `tests/unit/test_fixed_step_clock.cpp`: a pre-roll start steps on the full render's instants, with a control
    showing the old formula is off on those frames;
  - `tests/unit/test_frame_range.cpp`: the range and the clock agree on every frame, on and off the grid, at 30 and
    29.97 fps;
  - the end-to-end case is ADR-2235's intermittent-rocket range (`test_particle_preroll_gpu.cpp`).

## Problem

ADR-990 made `FixedStepClock` hand out frame k of a sequence started at `start` as `start + k/fps`. For a render
from 0 that is `k/fps`. A sequence that starts mid-film computes its start by subtraction, though. ADR-2235's
pre-roll starts at `start - frames/fps`, and that lands a hair off the frame-grid instant a render from 0 gives the
same frame:

- The rocket test's 2.8 s range, 25 frames back, starts at 1.9666666666666663. Frame 59 of the film is
  1.9666666666666666.
- Stepped as `start + k/fps`, that pre-roll read the timeline 1 ulp early on 22 of 30 frames.
- At the film's 2.0 s it read 1.9999999999999998. There, a step key at 2.0 has not switched yet, and the
  `floor(rate·t)` spawn count (ADR-360) is 599, not 600.
- So the range's particles differed from the full render's (E gate run 2, `test_particle_preroll_gpu.cpp:324`).

The same 1-ulp offset reaches anything that reads the timeline at a threshold: step keys, integer spawn counts, cue
edges.

## Decision

- A start within 1e-6 frames of the grid (`|start·fps - N| <= 1e-6`) is frame N of the film. Frame k after it is
  `(N + k)/fps`, the very double a render from 0 gives frame N + k.
- A start off the grid keeps ADR-990's `start + k/fps`.
- `frameInstant` is the one spelling: `FixedStepClock` and `FrameRange::timeOf` both call it, so the clock and
  the range's "what time is frame f" cannot drift.
- `seek` and `restartAt` snap the start the same way, so a seek's landing frame is on the grid too.

## Consequences

- **Byte-identity.** Renders from 0 are unchanged bit for bit (N is 0, and `0/fps + k/fps` is `k/fps`).
- **Live and the editor** run on `RealtimeClock` and are untouched. Every `FixedStepClock` user is offline or
  headless: render jobs, captures, the benchmark loop and tests.
- **Mid-film ranges and seeks** move in the last bits, toward the render from 0. Their md5s change wherever
  something reads the timeline at a threshold. That is the intent.
- **Interaction with ADR-2239** (Agent 4, `eng/115-route-seek`, `1a97eaec8`: a seek replays on the job's frame
  rate):
  - `git merge-tree` against E: no conflicts.
  - At an integral fps, 2239's replay instants are `k/rate`, the same doubles as `(N + k)/fps` here. The seek's
    replay lands on the instant this clock's first tick then hands out, so the two compose and the merge order
    does not matter.
  - Before this ADR, the replay landed on `59/30` while the first played frame said 1.9666666666666663.

## Follow-up (owner: Agent 4, a small ADR-2239 change after both merge)

At a non-integral rate such as 29.97, ADR-2239's `runTo` and `seekExact` spell replay instants as `k·dt`, while this
clock spells `(N + k)/fps`. The last bits can differ, so range == full is not guaranteed at NTSC rates. The fix is
for 2239's replay to spell `k/fps`, by passing the rate rather than `dt`, or to call `frameInstant`.

## Amendment: the clock's frame 0 is the start, the film snaps its own start

`frameInstant` snapped frame 0 too, so a clock restarted at an arbitrary second (an interactive seek, a test's
`restartAt(seconds)`) answered with `N / fps`, which can be one ulp from the second asked for. That broke
`restartAt`'s contract (the next tick returns the start itself). Now `FixedStepClock` hands out its start exactly at
frame 0 and steps on the grid from frame 1; `frameInstant` and `FrameRange::timeOf` are unchanged. The offline film
callers (`FrameRange`, the render job's warm-up, probe, history play, range start and pre-roll start) pass
`frameInstant(start, fps, 0)` themselves, so a range's frame 0 is still frame N's double from a render from 0. A unit
test pins `restartAt(t)` then `tick` for on- and off-grid t at 24, 30 and 60 fps. The two clock tests that restarted
a film at the raw start now restart at the snapped one.
