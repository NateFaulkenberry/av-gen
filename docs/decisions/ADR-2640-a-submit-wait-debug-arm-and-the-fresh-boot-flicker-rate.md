# ADR-2640: a submit-wait debug arm, and what the offline flicker looks like on a fresh boot

Status: accepted

## Context

ADR-2551 left one proposed experiment: submit every command buffer of a frame with a full wait between them, run many times, and see whether the offline Neon Dreams flicker goes away. A flip means a missing dependency between two submissions. Every renderer submission went straight to `Queue::Submit`, so there was no single place to make it wait.

## Decision

`gpu::Context::submit(commands)` is the one place the renderer submits a command buffer (the scene splits, the cloud bands, the environment seam, particles, the simulation, the readback ring and the render job). Unset it is exactly `Queue::Submit`. With `AVGEN_SUBMIT_WAIT` set it also waits for the queue to drain after every submission, so no two submissions are ever in flight together. It is in the command-line reference. Pictures are unchanged (the full render suite is the check).

## Measured (fresh boot 2026-12-13, ND 45:46.5, 480x270, 12 fps, 18 frames, 1 GPU-lock hold per batch, frames kept)

- Control, 40 renders: no structural flicker (the 8 to 13 of 255 mean difference of ADR-2551's two flips) in any. Two renders (5%) differed from the modal render in every frame by one level in a handful of pixels: worst pixel difference 1/255, mean difference 0.0002 to 0.0004 of 255 (PSNR 82 to 100 dB). That is the one-level warm-up difference ADR-2551 already names, whole-run rather than isolated frames.
- `AVGEN_SUBMIT_WAIT`, 16 renders: no difference of either kind in any.
- An earlier batch on the old boot (7+ days uptime) had 4 of 6 wait renders aborted by the macOS watchdog (rc 5) and was discarded.

## Consequences

The structural flicker was not reproduced in 56 renders, so this cannot say whether the wait arm removes it: the wait arm's 0 of 16 against 2 of 40 for the one-level flips is not significant either (at 5%, 0 of 16 happens 44% of the time). What is established: the flicker's rate on a fresh boot is below about 5% (95% bound on 0 of 56 is 5.3%), the one-level whole-run difference is real and about 5%, and the arm now exists, so a future flip can be run against it. No renderer change is justified by this evidence; a fix needs a flip first.
