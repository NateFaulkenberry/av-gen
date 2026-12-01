# ADR-2341: the hybrid is an API renderer

- Status: Proposed (2026-12-01), eng/hybrid-rt-h6 (Hybrid RT phase H6, the API and Studio contract; AUDIT §7)
- Code: `api/renderers.{hpp,cpp}` (the renderer table), `api/trace_coverage.{hpp,cpp}` (coverage rows as findings),
  `api/render_tools.cpp` (`renderer`, `pathtrace`, `render.renderers`, `render.coverage`), `api/engine_host.cpp`
  (the trace phases; a show interrupts a trace), `app/hybrid_trace.{hpp,cpp}` (the per-frame trace, shared with
  `--hybrid`), `app/render_job.{hpp,cpp}` (`FrameHookStatus`), `app/offline_render.cpp` (hybrid jobs),
  `api/warning_codes.hpp` (four `trace.*` codes)
- Tests: `tests/unit/test_api_jobs.cpp` (`[adr2341]`), `tests/rendering/test_engine_host_gpu.cpp` (`[adr2341]`)

## Context

Since ADR-2256 the hybrid (traced-opaque mode) renders through `avgen --hybrid` only. An outside client (Studio, an
agent, `avgen call`) had no way to find out the hybrid exists, what it takes, what it will drop, or to start, watch
and cancel a hybrid render. The API's job path (ADR-2159) steps a `RenderJob` on the host thread, which must keep
answering calls; a hybrid frame traces on the CPU for minutes at production samples.

## Decision

- **One renderer table** (`api/renderers.cpp`): raster (the default), pathtrace and hybrid.
  - `capability.list` gains a top-level `renderers` array: `{id, supported, jobs, backend?, requires, denoise?,
    note?}`. It is top-level, not `features.renderers`, because `features` is an array of feature-id strings
    (ADR-2152) and stays one.
  - `render.renderers` (new, read-only): each renderer's settings as a JSON Schema with ranges (samples 1–65,536,
    bounces 0–64, seed, threads 0–1,024, denoise), this project's defaults (its `"pathtrace"` block, ADR-366),
    whether this build can denoise, and which layers each half of the hybrid draws.
  - `pathtrace` is listed with `jobs: false`. The tracer alone is not a job renderer at this API level:
    `render.start` refuses it UNSUPPORTED with the recovery `avgen --pathtrace`.
- **`render.start` and `render.capture` take `renderer` and `pathtrace`.**
  - `renderer: "raster" | "hybrid" | "pathtrace"`, default raster. A raster job is exactly the job it was.
  - `pathtrace` (hybrid only; refused on a raster job) is put on top of the project's `"pathtrace"` block and
    validated as the block is (`PathTraceSettings::fromJson`). Denoise in a build without OIDN is UNAVAILABLE.
  - The request, the submitted answer, and provenance's `render` say `renderer`. The request and the submitted
    answer give the trace settings in effect.
  - A hybrid job's supersampling is off, as `--hybrid`'s (the trace supplies the anti-aliasing).
  - The API job is a `RenderJob`, so it is an offline deliverable: ADR-2255's and ADR-2340's refusals (live, Draft)
    stand and never apply to it.
- **One per-frame trace, two ways to run it** (`app::HybridFrameTracer`). `--hybrid` calls `trace` on its own thread
  between releasing and re-taking the lock, as before; the CLI's output is unchanged.
  - The API job uses `frameHook`. It settles the job's GPU work, starts the trace on the tracer's thread and answers
    `FrameHookStatus::Pending`. `RenderJob::step` then returns without encoding. The next step re-offers the same
    frame (the engine is not ticked or updated again) until the hook answers Ready with the traced frame handed over.
  - `GpuRenderJob::step` does not step the job while its trace runs, so nothing touches the job's engine meanwhile.
- **The machine's GPU lock is held for the whole hybrid job, trace included** (113's review, the coordinator's
  ruling).
  - A heavy CPU trace is lock-worthy work: the programme runs the CPU suite under the lock and counts timing only
    below load 8, so nothing else's GPU job or timing run may start beside an 8-thread trace.
  - The alternative, letting the lock go per frame and retaking it, would put a new ticket at the back of the ADR-2300
    FIFO once a frame: an N-frame render would queue behind the whole machine N times and could time out mid-render.
  - If GPU idle time during a trace ever matters, that is a separate lock lane with its own ADR.
  - `job.cancel` releases the lock as promptly as a raster job's: the trace stops at its next sample batch and the job
    finishes (`finishActive` releases it).
  - The serve loop, `avgen call`'s loop and the headless batch loop poll a tracing job (`EngineHostJobStats::tracing`)
    rather than spin.
- **A show stops a running trace** (ADR-2167). When a show starts, the host calls `GpuRenderJob::interrupt`. The trace
  stops at its next sample batch, by the check `job.cancel` uses, and its work is dropped. The job pauses as between
  frames; when the show stops, the held frame is traced again from its start (same snapshot, same seed: the same
  frame). `result.trace.interruptions` counts the traces redone.
- **`job.status` while a hybrid job runs:**
  - `phase` is `tracing frame N of M: <stage>`, where the stage is TraceJob's name: building scene, building
    acceleration, rendering (with `, s of S samples`) or denoising. Otherwise it is the usual phases.
  - `progress` counts a traced frame by its samples, a real fraction; the scene and BVH builds count nothing.
  - A new record field `trace` holds `{active, stage, frame, samplesDone, samplesTotal, framesTraced}`. It is null
    for a raster job.
  - `job.cancel` reaches the tracer: the trace stops between sample batches, and the held frame is not written.
- **Coverage, before and after.**
  - `render.coverage {time | frame, fps, renderer: hybrid | pathtrace}` (new, read-only, CPU only) works like
    `probe.frame` with a time. It is a job-class read (`ExecutionClass::Job`, as `document.validate`): the live
    policy refuses it during a show, and its handler refuses it BUSY with `retryAfterMs` for every client kind,
    Studio's included. Its answer is kept per (session, project and scene revision, renderer, fps, time), so asking
    again for an unchanged project is a lookup (`cached: true`). A private Offline engine is loaded from a copy of the session's project, sought and
    updated once. The tracer's snapshot of that frame is reported as `{rows, caveats, findings}`.
  - Each row is `{feature, support, detail, count, code}`. The findings are the rows that are not full, plus the
    tracer's caveats, under four new finding codes: `trace.degraded` and `trace.unsupported` (warning),
    `trace.composited` and `trace.caveat` (info). The codes are published in `docs/api/errors.md`.
  - A hybrid job's `result.trace` is `{renderer, samples, bounces, seed, threads, denoise, framesTraced,
    traceSeconds, denoiseSeconds, interruptions, coverage}`, where `coverage` is the same shape for its first traced frame.
  - `result.warnings` stays the job's logged warnings as strings. Changing that array's element type would break
    every client that reads it.

## Limitations

- **Path-trace jobs.** A path-trace-only job is not an API job (`jobs: false`); `avgen --pathtrace` renders it.
- **Coverage.** `result.trace.coverage` is the first traced frame's. A range whose content changes reports later
  frames' dispositions only in the log.
- **Studio's Render panel.** The panel's own jobs (ADR-2165, local) stay raster. Studio reaches the hybrid through
  the session's tools like any client.
- **History frames.** A hybrid job with `history: play` renders its history frames raster and discards them, as
  `--hybrid`'s pre-roll does. Only the temporal effects' history sees them.
- **Carried from H3–H5:**
  - motion blur in the hybrid is the camera's only;
  - generators and raymarched SDFs are absent from the hybrid frame (render.coverage names them);
  - many-light sampling is deferred.
