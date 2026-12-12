# ADR-2551: an env-gated hash of every per-frame GPU upload, to find the offline flicker's input

Status: accepted

## Context

About 3% of offline Neon Dreams renders (2 flipped runs in 60-70) differ from the stable result in one to three frames out of 18. The difference is structural, not grain: a mean absolute difference of 8 to 13 of 255 concentrated in the middle band (beams, city, crowd), and each flipped frame is nearer the previous frame than the stable render of it is. That looks like a stale per-frame input or a late asynchronous result. The CPU side had been shown deterministic (a scratch test hashed the crowd, transforms, lights, camera, rig palettes, drivers and parameters over 233 frames), but the bytes the renderer actually hands the GPU had never been hashed, and a bisect needs about 100 clean runs per commit, so it cannot start without a signal.

## Decision

`AVGEN_FRAME_INPUT_HASH=<path>` writes one JSON line per `SceneRenderer::render` call (pre-roll calls included, numbered from 0). The line lists every upload site (`file:line`) with the number of uploads, their bytes, and an order-independent sum of a hash of each upload's offset, size and bytes. Every `Queue::WriteBuffer` in `src/rendering` now goes through `gpu::writeBuffer` (`src/gpu/frame_input_hash.hpp`), so no per-frame upload is missed by having been listed by hand: crowd and skin joints, instance and object uniforms, the light list and cluster parameters, beam and cloud parameters, the frame block with the camera, the particle and simulation blocks. Two renders of one range compare line by line; an image that differs where every site hash is equal puts the cause past the CPU inputs.

Unset, `writeBuffer` is one cached boolean test and then exactly the old call. Checked: three frames of Neon Dreams and of the helix example render to the same md5 with the base build, with this build and the variable unset, and with it set. Not covered, and said so in the header: `WriteTexture`, buffers filled through `MappedAtCreation`, and anything the GPU computes (particle and simulation state, the temporal history). The variable is in the command-line reference, which a repository test requires of every `AVGEN_` name the source reads.

## Result of the first use

Twenty renders of the 18-frame window (45:46.5 at 12 fps, 480x270, one GPU-lock hold) gave identical images in every frame, and the 235 hash lines of every run were identical to each other, site by site. No frame flipped, so this run names no source. At a 3% rate, 20 clean runs happen about 54% of the time; they bound the rate below about 14% at 95% confidence and say nothing more. What the run does establish: no upload the renderer makes in this window varies from run to run, with the run's own wall clock, thread timing or load, so a flip, when one comes, is not a CPU-computed input that differs.

## Consequences

The next flip, in any scene, names its upload or clears them all. Until then the candidates are on the GPU side: the temporal history and the split submissions of a heavy frame (ADR-2445), the particle and simulation state, or a Metal-level event of the kind the warm-up note describes (which is 1 LSB, so not enough alone). Offline renders already wait for compiled materials (`Blocking`) and never defer pipelines (that is the interactive app's switch), so late pipelines are ruled out. A proposed next step, not taken here because it changes the render path: a debug arm that submits every split submission with a full wait between them, run 40 times; if the flips vanish, the missing dependency is between two submissions.
