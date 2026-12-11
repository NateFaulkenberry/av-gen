# ADR-2472: the offline cloud march's band budget is 2^27, so a steady frame's march is one band

- Status: Proposed (2026-12-11), eng/115-watchdog-cost. The measurements below are filled in from the review folder
  `19-watchdog-cost` and `20-watchdog-budget`.
- Builds on ADR-2445 (split submissions, the 2^26 offline band budget), ADR-2131 (the banded march).
- Code: `src/rendering/cloud_renderer.hpp` (`kCloudMarchUnitsPerSubmitOffline`).
- Tests: `tests/rendering/test_draft_view_gpu.cpp` (`[adr2445]`, the band counts).

## Context

ADR-2445 cut every offline cloud march into bands of 2^26 units (about 37 ms) so a loaded GPU could not stretch one buffer
into the macOS watchdog. The Neon Dreams bench frame (960x540, 45 to 46.5 s) got about 20% slower in wall time and about
28% in GPU time, a cold 1080 frame 17 to 70% slower. An interleaved A/B (five reps, relaxed to four in the second hold)
isolated it:

- splitting the frame into six buffers costs nothing measurable;
- the cost is the banded cloud march itself, which takes 36% to 54% more GPU time than one pass (band view 480 ms in 7
  bands against 354 ms in one; reveal 415 against 270; bench 149 in 2 bands against 98 in one);
- it is not the CPU wait between bands (removing it changed nothing), so that wait stays;
- an unbanded march is not an option: with no banding 4 of 5 cold band runs and 3 of 5 bench runs were killed by the
  watchdog.

## Decision

The offline budget is 2^27 (about 75 ms a band at the rate ADR-2131 measured). A cold or pre-roll frame's 960x540 march
(128 steps, 6 taps) is four bands instead of seven; a steady frame's 480x270 march is one band instead of two. A flat
budget does the warm/cold split by itself, because the two states march at different resolutions, so no frame-state
switch was added. The live budget (2^30) and the six split points are unchanged.

## Consequences

The longest single march buffer doubles (about 37 to 75 ms measured at the unloaded rate); the gate for this change was no
more watchdog kills than the 2^26 budget under the same load, 0 black frames, and a clearly lower bench wall time.

## Revisit triggers

A watchdog kill on a frame whose march is one or four bands at this budget; a scene whose steady march is larger than
480x270 (more bands, still one cost per band).
