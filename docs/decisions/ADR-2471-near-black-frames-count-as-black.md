# ADR-2471: a frame of nothing but grain and dither counts as black

- Status: Accepted (2026-12-11), eng/115-watchdog-followups
- Builds on ADR-2445 (the black-frame failure rule), ADR-1977 (output dither).
- Code: `src/gpu/blank_frame.hpp` (`noiseCeiling8`, `isBlackFrame` with a ceiling); `src/app/render_job.cpp` (`handleFrame`, the
  per-frame ceiling recorded at submission); `shaders/tonemap.wgsl` (where the noise is drawn, unchanged).
- Tests: `tests/unit/test_blank_frame.cpp` (`[adr2471]`), `tests/rendering/test_draft_view_gpu.cpp` (`[adr2471]`).

## Context

ADR-2445 fails a render on a frame whose every sample is exactly zero. The ray tracing evaluation's three silent black frames
(2026-12-10) were not: mean about 2.8/255, max 10/255. The output stage (`tonemap.wgsl`) adds film grain and the ADR-1977
dither after the tone map, so a frame whose passes wrote nothing still leaves with noise on it. A recurrence would have
passed the exact-zero test and exited 0.

## Alternatives considered

1. Test the frame before grain and dither. Needs a copy of the pre-noise target read back (or a GPU-side reduction) per
   frame, a second readback path, and it would test a different image from the one written.
2. A fixed threshold (say max <= 16). Wrong both ways: grain 1.0 reaches about 69/255, and a dark lit night frame can sit at 8.
3. A threshold derived from the frame's own grain and dither (chosen).

## Decision

`noiseCeiling8(grain, dither)` is the most the output stage's noise alone can write over nothing: grain adds at most
`grain * 0.06` in linear light (the negative half clamps at zero), the sRGB encode lifts it, the triangular dither adds at most
`dither` 8-bit steps, plus one for rounding. Zero with neither on. `RenderJob` records the ceiling from the scene's post
settings when it submits each frame; `handleFrame` treats the frame as black when no sample exceeds that frame's ceiling (the
coarse sample first, then every pixel). EXR frames carry no grain or dither, so their ceiling is 0 and the test is exact as
before. The ADR-2445 semantics are unchanged: an all-black run fails at finish; a black frame after a lit one fails only with
GPU-time-collapse evidence or a device error, otherwise it warns; a scripted cut and a fade in from gain 0 (Neon Dreams) render.

## Consequences

A frame whose lit content is entirely below its own noise ceiling reads as black. That needs a dark frame under heavy grain
(grain 0.3 reaches about 36/255); a single pixel above the ceiling (a star) makes the frame lit, and a mid-run false positive
only warns unless the GPU time also collapsed. The previous-frame "lit" gate (mean above 0.02) already ignored grain-over-black.

## Revisit triggers

A second noise stage after the tone map (the ADR-1065 display dither, mosaic) that the ceiling does not model; a scene whose
night frames sit under the ceiling and trip an all-black failure.
