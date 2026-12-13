# ADR-2641: why a banded cloud march costs more GPU time than one job

Status: accepted (finding; no budget change)

## Context

ADR-2445 and ADR-2472 split the offline cloud march into row bands so no command buffer runs into the macOS watchdog; the banded march costs 36 to 54% more GPU time than one pass, and why was open.

## Decision

Two diagnostics: `AVGEN_TIMELINE_SPANS` makes each cloud pass write its own start timestamp, so the time between passes (`clouds.gap`) is told apart from the pass's own duration, and `AVGEN_PASS_DUMP` prints every landed frame's timeline intervals to standard error. Both are in the command-line reference; neither changes a picture.

## Measured (ND 45.0 s, 1920x1080, march 960x540, one frame, 2 repetitions, quiet GPU; per-band GPU ms)

| bands | band times | march total | max band |
|---|---|---|---|
| 1 | 268 | 268 | 268 (killed by the watchdog in 1 of 2 runs) |
| 2 | 239, 116 / 259, 116 | 355 / 375 | 239 to 259 |
| 3 | 182, 134, 19 / 225, 127, 19 | 353 / 371 | 182 to 225 |
| 4 (current) | 196, 131, 128, 13 / 205, 131, 110, 13 | 464 / 459 | 196 to 205 |
| 7 | 183, 89, 88, 104, 50, 18, 10 / 202, 89, 88, 102, 51, 18, 9 | 551 / 567 | 183 to 202 |

At the steady 480x270 march (one band at the default budget) the pass is 112 ms in one pass; at 960x540 output with a 480x270 march, 2^25 gives 4 bands, 211 ms (+88%), 2^24 gives 7, 282 ms (+150%).

- The gap between bands is 1 to 3 ms in all of them: it is not idle time, the waits between bands, or submission cost.
- A band's time is set by the heaviest rows it holds, not by its height: the top 1/7 of the frame takes 183 to 202 ms by itself, as long as the top 1/3 (182 to 225) and 70% of the whole single pass. Rays through the cloud layer are long and cannot be shortened; in one pass the rest of the frame's work overlaps them, in a band the GPU waits for the slowest ray, and every band that contains heavy rays pays it again. The light bands (10 to 20 ms) are cheap.
- So the overhead is a per-band latency floor of the longest rays, about 100 ms for each heavy band at 1080, and splitting further does not lower the worst band (about 200 ms from 3 bands to 7) while it adds a floor per heavy band.
- Keeping the bands in one command buffer was not a usable control: the 2-band single-buffer run was 321 ms against 365 and its repeat was killed by the watchdog.

## Consequences

No budget change is made here. The measurement says the 1080 cold frame would cost 23% less (353 against 464 ms) at 3 bands with no larger worst band than 4 bands has (182 to 225 against 196 to 205): a budget of about 1.6e8 units instead of 2^27 gives 3 bands there. That is only verified at 1080 on a quiet GPU; the watchdog margin at 4K and under load (the ADR-2472 stress) has not been run, so the change is proposed, not made. The plain cloud scene asked for (Rainbow World offline) draws no cloud march pass in the frames tried (its clouds are geometry), so Neon Dreams is the only cloud-march profile. Any equal-height banding hides the real cost distribution; cost-weighted bands (from the previous frame's per-band times) would be the next lever and are not cheap.
