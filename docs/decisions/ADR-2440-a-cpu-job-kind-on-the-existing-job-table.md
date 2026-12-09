# ADR-2440: a CPU job kind on the existing job table (E27)

- Status: Accepted (2026-12-09), eng/113-asset-tools
- Code: `src/api/cpu_jobs.{hpp,cpp}` (`CpuJobRunner`, `CpuJobContext`, `startCpuJob`), `src/api/session.{hpp,cpp}`
  (`Session::cpuJobs`, started cancel in `close`), `src/api/render_tools.cpp` (the job record's `kind` enum).
- Tests: `tests/unit/test_api_asset_tools.cpp` ("the CPU job runner ...", "a job that throws ...").

## Context

`asset.inspect` and `project.validate` are seconds of CPU work. A tool body runs on the host thread, which in Studio is
the frame loop, and the only job kind was a GPU render the host steps between pumps. `project.validate` was therefore
classed `job` and refused during a show, and still stalled every frame outside one.

## Decision

A CPU job is a worker thread owned by the session (`CpuJobRunner`) that reports into the SAME `JobTable` a render does.
The tool body does what needs the Engine (resolve paths, write a scratch copy), creates the record, submits, and returns
`{job, state, kind, tool}`; the envelope's `job` is set exactly as for `render.capture`. The worker moves the record
`running -> succeeded | failed | cancelled`, sets `progress` and `phase`, and puts `outputs` and `result` on it.
`job.status`, `job.wait`, `job.cancel`, `job.list` and the progress events are unchanged; nothing about a render
job's record changes. Only the `kind` enum of the record widens (additive): `inspect`, `preview`, `validate`.

Rules a job body keeps, which is why no lock is needed: it never touches the session's Engine, registry or path policy
(its inputs were copied in); it polls `cancelled()` (`job.cancel` sets the table's flag) between stages; it never throws
(a throw fails the job `INTERNAL`). A cancelled job ends `cancelled` with no error. At most four run per session; a
fifth is `BUSY` and its record is discarded, as a refused render's is. `Session::close` cancels and the destructor joins
every worker, and the runner is destroyed before the table it reports to.

## Consequences

A CPU job still uses the machine, so every tool that starts one is `liveShow: never` (ADR-2411) and Studio's own session
is exempt as it is for every `never` tool. What moved is the host thread: it is free while the job runs.
A CPU job cannot be cancelled in the middle of one decode call (one image, one `loadScene`); it stops at the next stage.
