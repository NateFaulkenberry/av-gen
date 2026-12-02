# ADR-2343: an offline render logs the GPU's time per frame, and a hybrid frame its rays and BVH update

- Status: Accepted (2026-12-02), eng/hybrid-rt-h7 (the Neon Dreams evaluation, spec 02 §7)
- Code: `app/render_job.{hpp,cpp}` (`sampleGpuTime`), `app/hybrid_trace.cpp`

## Decision

- **GPU time per frame.** A `RenderJob` reads the renderer's timestamp timeline (`gpu::FrameTimeline`, the numbers the
  live profiler already uses), counting each landed frame once. Its completion log gives the frames timed, the mean
  and the maximum.
  - Before the range's first frame, the job waits for the queue and sets aside the timestamps of the warm-up,
    pre-roll and history frames, so only the range's frames are counted. After the last frame it waits, bounded at
    about 200 ms, for those frames' timestamps to land.
  - A device without timestamp queries says so instead of reporting a number.
  - These waits change when the job blocks, never what it draws: the frame hashes are unchanged (the gate's md5s).
- **A hybrid frame's cost.** Each traced frame logs:
  - its snapshot, BVH, sampling and denoise times;
  - the primary and shadow rays cast;
  - what the acceleration update rebuilt: objects, triangles built and reused, instances that moved, and whether the
    top level was rebuilt;
  - Embree's own memory, held and peak.
- These are what spec 02 §7 asks the evaluation to report: GPU time, rays, the initial build against the update, and
  memory. Peak GPU memory is not exposed through Dawn/WebGPU. On Apple Silicon's unified memory, the process's peak
  memory footprint (`/usr/bin/time -l`) includes the GPU's allocations, so that is what the evaluation reports.
