# ADR-2445: an offline frame is submitted as several command buffers

- Status: Accepted (2026-12-09), eng/115-gpu-watchdog
- Builds on ADR-2131 (the execution stamp), ADR-2421 (the gate that found it).
- Code: `src/rendering/scene_renderer.{hpp,cpp}` (`setSplitSubmissions`, `splitSubmission`, `frameSubmissions`);
  `src/app/render_job.cpp` (the offline job asks for it).
- Tests: `tests/rendering/test_draft_view_gpu.cpp` (`[adr2445]`).

## Context

The ADR-2421 repeat check rendered Neon Dreams 45-46.5 s six times on each of main and a branch. Four of twelve runs
failed with exit 5: `[gpu] readback ring, frame N: the GPU did not run the commands (... kIOGPUCommandBufferCallbackErrorTimeout)`,
on frames 0, 1, 2 and 17, on both sides. The Neon Dreams integration proof (veil, offline) failed the same way.

The cause: `SceneRenderer::render` encodes a whole frame into one encoder, and the offline path adds the readback copy to
it, so a Neon Dreams frame is ONE command buffer carrying 400-540 ms of GPU work (clouds, the lit scene over 8 M
triangles, the shadows, the post chain). macOS aborts a command buffer that runs past its watchdog and ignores that
process's later submissions. With another process using the GPU the frame's wall time stretches (the render logs show
the render thread waiting about 2 s for the ring), and a buffer that long is the one that is aborted.

## Decision

1. `SceneRenderer::setSplitSubmissions(true)` makes `render` finish and submit the encoder at six pass boundaries, then
   carry on in a fresh one: before the background pass, the scene pass, the Environment seam (the clouds), the volumetric
   atmosphere, the post layers and the built-in post chain. Each split is between passes, where nothing is open, and
   replaces the caller's own encoder variable, so the readback copy and the execution stamp are still the last commands,
   in the last buffer.
2. Queue order is submission order, so every pass sees what it saw before. The picture is the same bytes
   (`[adr2445]` checks a split frame and its successor against a whole one).
3. Only `RenderJob` asks for it. Live frames are one buffer, as before: they are short, and a split costs a submit.
4. A buffer the OS aborts still misses the stamp, so the failure stays loud (ADR-2131). Splitting does not retry it; it
   makes each buffer a sixth of the length.

## Measured (2026-12-10, `AVGEN_SEGMENT_TIMING=1`, ND 45:46.5 at 960x540, quiet and under 8 CPU burners)

Per-buffer GPU time with the six splits: shadows 26-96 ms, background 14-28, scene 43-63, **clouds.march 121-124 ms in
steady state and 210-514 ms on the first (pre-roll) frames**, resolve and composite under 2 ms each, environment rest
2-7, volumetric 9-10, post layers under 2. The march was one band at the 2^30-unit budget, so it was the only buffer
that was ever hundreds of milliseconds. The six-way split alone left 4 of 12 runs aborted.

## Decision, continued

5. `setSplitSubmissions(true)` also sets the cloud march's budget to `kCloudMarchUnitsPerSubmitOffline` (2^26, a
   band of about 37 ms at the rate ADR-2131 measured), so the march is cut into several buffers (row bands, already
   bit-identical). The 2^30 default guards only the unloaded 5 s limit and stays for live frames. The test forces the
   march to 4 bands and compares it with a whole frame.

6. A frame the GPU only partly ran reads back black with exit 0 (Neon Dreams hybrid runs, 2026-12-10: three renders,
   180-210 ms of GPU time against about 480 ms for a healthy frame). `RenderJob::handleFrame` confirms a black coarse
   sample over every pixel (`gpu::isBlackFrame`, `src/gpu/blank_frame.hpp`). A black frame after a lit one is a cut to
   black the scene may make on purpose (a blackout on a beat, an end card), so it fails the job, naming the frame, only
   with evidence the GPU failed: its GPU time is under half the median of the last lit frames' (`app::GpuTimeWatch`, at
   least 3 lit frames of history, and a median of at least 100 ms: a cheap frame's time is noise, and a cut to black on a
   96x54 test frame failed the render until that floor was added), or the device's error count rose since the frame before. Otherwise a warning is
   logged and the render goes on. `finish` fails the job when every frame read back was black. `--render`, the API's
   render jobs and `--hybrid` all run the same `RenderJob`. The timeline's readings are paired to frames in submission
   order; a dropped reading can shift one by a frame, which can only remove evidence, never invent it.

## Consequences

- Six extra `Finish` and `Submit` calls per offline frame (microseconds of CPU).
- A frame's GPU time is unchanged; the longest single buffer is the scene pass, then the clouds.
