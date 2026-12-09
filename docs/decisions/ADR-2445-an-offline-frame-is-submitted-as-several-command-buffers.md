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

## Consequences

- Six extra `Finish` and `Submit` calls per offline frame (microseconds of CPU).
- A frame's GPU time is unchanged; the longest single buffer is the scene pass, then the clouds.
