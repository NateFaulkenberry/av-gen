# ADR-2256: the hybrid job -- one engine, a trace per frame, the GPU lock only around the raster

- Status: Accepted (2026-11-27), eng/hybrid-rt (Hybrid RT H3.3)
- Code: `app/hybrid_cli.{hpp,cpp}`, `app/render_job.{hpp,cpp}` (`setFrameHook`, `settleGpu`), `app/main.cpp`,
  `app/application.{hpp,cpp}` (`--hybrid`), `app/cli_batch.hpp`
- Tests: `tests/unit/test_pathtrace_hybrid.cpp` (`[adr2256]`), `tests/unit/test_cli_batch.cpp`

## Decision

1. **`avgen --project p --hybrid <out>`**, with `--render`'s output kinds (PNG or EXR sequence, video), `--size`,
   `--fps`, `--tier`, `--aov`, and the trace's `--pt-samples`, `--pt-depth`, `--pt-threads`, `--pt-seed` over the
   project's `pathtrace` block. One frame at `--pt-seconds`, or `--range a:b`. Supersampling is off: the trace
   supplies the anti-aliasing and the traced frame is the target's size.
2. **One engine.** An ordinary `RenderJob` walks one offline engine through the range. Its frame hook runs after the
   engine is updated to the frame's `FrameTime` and before the renderer encodes it: the snapshot is that scene, so
   the trace and the raster see one instant (programs, effects, clouds). The pre-roll and history frames are not
   traced; they are discarded and only the temporal effects' history sees them.
3. **The lock (tools/gpu-lock.sh's protocol, `api::GpuLock`).** Superseded by ADR-2342: the run now holds it
   throughout. Held for the device, the pipelines and the warm-up,
   then per frame: the job settles its GPU work (every readback handed over, the queue idle), releases the lock,
   traces, and takes it back for the raster. A hybrid run under `gpu-lock.sh` finds the lock its wrapper holds and
   keeps it. `AVGEN_GPU_LOCK_TIMEOUT` bounds each wait.
4. **The traced frame** (`tracedFrameFrom`): a pixel is the surface when at least half its samples hit; then its
   radiance, emission, normal and roughness are the means over the samples that hit and its depth and id the first
   hit's. A silhouette against the sky is therefore the surface or the sky, never the surface blended with the
   tracer's own idea of the sky, so no halo of the tracer's background can appear where the raster's sky, stars and
   clouds are drawn. The cost is that a surface's edge against the sky is resolved at one decision per pixel, as the
   raster's own is; edges between two traced surfaces keep the trace's anti-aliasing.
5. Denoising (`--pt-denoise`) is refused until H5.
