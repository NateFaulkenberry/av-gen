# ADR-2885: the first cloud-march frame of a renderer is cut thin, and a band's time can be logged

Status: accepted (2026-12-17), eng/engine-followups-1217

Builds on ADR-2710 (a march band is cut to a learned time).

## Context

Headless raster, 1280x720, Neon Dreams no-fireworks project, t = 47.3333, camera pose `135.5,121.7,28.0,146.8,124.6,37.0,50`
(low, looking up through dense cloud) failed with `[clouds march band 1/14]: the GPU did not run the commands` (ADR-2700). It
reproduced 1 run in 3 on the code before this change. Band times from `AVGEN_SEGMENT_TIMING=1`, which now prints each band:

- A renderer's first march frame has no learned row costs, so ADR-2710 assumed an even cost per row from a budget of 2^24
  units: 14 bands. At this pose the rows are not even: band 1 (rows 0-27, the sky seen through the cloud) took 63 to 76 ms and
  bands 2 to 9 33 to 50 ms, against the 25 ms target; the rows below the horizon took 2 to 5 ms. Two renderers meet this
  first frame in a run (the pipeline warm-up renderer and the job's), so the heavy band was submitted twice per run.
- From the second frame on the bands are learned: 20 bands, each 18 to 38 ms, the slowest 43 ms. Never the hang.
- The film's camera at the same time has no such rows (it looks along the sea).

## Decision

1. With no profile for the height, the even-cost assumption starts from 2^22 units (four times thinner than 2^24), so a first
   band that costs three times its share is still near the target. The cost is a few dozen more submits on a renderer's
   first frame only; every later frame is cut by the learned costs, as before.
2. `AVGEN_SEGMENT_TIMING=1` prints each march band's rows and time, and marks bands cut without a profile.

A pixel does not depend on its band (ADR-2710), so the picture is unchanged: the film camera's frames at 47.3333 and 47.3667
are byte-identical with and without this change (md5, see the report).

## Consequences

The repro passes 6 of 6 runs after the change. Revisit if a hang is seen on a frame whose slowest band the log shows under
25 ms, or on the first frame after a hard camera cut, where the learned costs are those of the shot before.
