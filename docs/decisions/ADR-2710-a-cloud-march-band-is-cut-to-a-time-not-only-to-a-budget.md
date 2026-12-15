# ADR-2710: an offline cloud march is cut into bands of a learned time, and the pipeline warm-up is split like the render

Status: accepted (2026-12-15), eng/115-gpu-hang-root

Builds on ADR-2131 (the banded march), ADR-2445 and ADR-2472 (the offline band budget, 2^27), ADR-2641 (a band costs its
slowest rays), ADR-2700 and ADR-2701 (a hang is detected and the render goes on from it).

## Context

Neon Dreams offline frames were killed by the GPU ("Caused GPU Hang Error", `kIOGPUCommandBufferCallbackErrorHang`, then a
GPU restart) in about two runs of three on the 22 to 26 s stretch, at 1080p, raster and hybrid. ADR-2700 and ADR-2701 made the
failure visible and recoverable; this one removes it. Measured on this machine, 14 and 15 Dec 2026:

- The killed buffers were always a cloud-march band or a buffer holding one, killed 70 to 220 ms after submit, and the same
  band index was killed again and again (the 6th of 14, the 4th of 7: the same rows, the horizon).
- No shader loop can run away: every loop in the cloud, volume, fog and environment shaders is a counted `for` bounded by a
  uniform or a clamped constant (the one insertion sort is bounded by 8). The Dawn robustness toggle, the resource
  suballocation toggle, half the march steps and no volumetric lighting made no difference to a hang that was happening.
- The rate followed what else wanted the GPU. Fresh-boot runs with the display asleep (20:54 to 05:05) had no hang in 56
  runs; the first run after the display woke hung, and so did most runs for hours after, whatever the arm.
- Smaller bands lowered the rate (a band budget of 2^25: 0 of 8 in one session, 11 of 12 in a worse one; 2^21: 0 of 8), so
  the cause is how long a single buffer holds the GPU, and the limit it is judged against moves with the load.
- The warm-up before the job (two throwaway frames) ran on a renderer that did not split: one buffer of a second or more,
  with the march in a single pass of 430 to 620 ms.

## Decision

1. The march's bands are cost-weighted. `CloudRenderer` keeps the cost of every march row in milliseconds, learned from the
   wall time of each band of the frames before (submit to drain), and places the edges of the next frame so each band is
   predicted at `kCloudMarchBandTargetMs` (25 ms) at most. The heavy rows get thin bands and the light rows share one. The
   work budget of ADR-2472 is still the lower bound on the band count. The last band is submitted and waited for as well
   (it was left open before), so it is timed. Offline renderers only (`setSplitSubmissions(true)`); live is unchanged.
2. The pipeline warm-up renderer is split too.
3. `AVGEN_CLOUD_BAND_UNITS=n` replaces the band budget and `AVGEN_NO_BAND_TARGET` turns the time target and the warm-up
   split off, as measurement arms. Both are in the command-line reference.

A pixel does not depend on the band it is drawn in (the test of ADR-2445 and the new one hold it bit for bit), so the band
count, which now depends on measured time, changes no picture.

## Measured

Neon Dreams 22 to 26 s, 1080p raster, 120 frames, ledger on, no supervisor: before 10 of 12 runs hung in an interleaved
session (`runs/summary.log`, arm f-old) and 4 of 4 in the next; after 0 of 4 and then 0 of 12 on a later quiet period; full
film with the supervisor on: 2107 frames, 0 restarts, black and outlier detectors clean. Hybrid 50 to 51 s: 2 restarts
before, 0 after. The three still frames compared pixel for pixel. The cost is in the README of the review folder.

## Revisit triggers

A hang on a frame whose slowest band the log shows under 25 ms (the target is then not the limit); a march so heavy that
every band is one row.
