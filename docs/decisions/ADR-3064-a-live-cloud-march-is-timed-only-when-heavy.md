# ADR-3064: the live editor times its cloud march only when the work budget bands it

Status: accepted (2026-12-18), eng/project-loading

Builds on ADR-2472 (the offline cloud budget, 2^27 march units a command buffer), ADR-2710 (a band is cut to 25 ms of wall
time, learned per row from waited bands), ADR-3060 (the live editor splits its frames).

## Context

With ADR-3060 the live editor took a render's timed march: every band, the last included, is submitted and waited on so
its wall time can be learned. In Neon Dreams' Inspect view pinned at Emergency (2026-12-18, `AVGEN_SEGMENT_TIMING=1`) the
march was 185x102 and still came out as four bands of 25.5, 26.0, 25.3 and 11.5 ms, the last one a single row. A waited
submission costs about 11 ms however little it holds, the learning put that cost on the rows, and the rows never looked
cheap again. The frame took 200 ms against 66 ms with the split off. With the band target off (the budget alone) it took
68 ms.

## Decision

`CloudRenderer::setMarchLiveTiming(true)` (set through `SceneRenderer::setLiveMarchTiming` for a windowed editor):

1. A march the work budget keeps to one band (under 2^27 units) is one pass in the frame's buffer, never waited on.
2. A march the budget bands (a heavy one: a project's first frames at a high level, a big canvas) is timed to the 25 ms
   target as a render's is, and first submits and drains what the frame encoded before it, so the first band's wall time
   is its own.

A render's renderer does not set it; its march is unchanged. `AVGEN_LIVE_MARCH_WAIT=1` is the A/B arm (every live march
timed, as ADR-3060 first shipped). The picture does not depend on any of it (the GPU test compares the two).

## Consequences

The heavy marches that hang the GPU are banded and waited; a light march costs what it did before ADR-3060. A march just
under the budget runs as one buffer of at most 2^27 units, the size ADR-2472 already lets a render's buffer be.
