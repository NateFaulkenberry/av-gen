# ADR-2178: job.wait does not count the wait for another process's GPU lock; that wait is a phase of its own

- Status: Accepted (2026-11-26), eng/engine-api-api3 (API level 3, phase B; S8 gap 9)
- Code: `api/jobs.{hpp,cpp}` (`JobRecord::waitingForLock`, `lockHolder`; `JobTable::wait`), `api/engine_host.cpp`
  (the lock poll sets and clears them), `api/render_tools.cpp` (the host-thread `job.wait`)
- Tests: `tests/unit/test_api_jobs.cpp` ("a job waits for the machine lock a live process holds, then runs")

## Context

S8 round 1: another user's suite held the machine GPU lock for most of an hour. The client's 30-minute `job.wait`
returned the job still `preparing`, and the client counted it as a failure. The phase said "waiting for the GPU lock
(held by ...)" in words, which a client cannot branch on.

## Decision

1. While a job waits for the lock its record says `waitingForLock: true`, `lockHolder: "'<name>' (pid <n>)"`, phase
   `waiting for the GPU lock`.
2. `job.wait` (on the caller's thread and on the host's) does not count that time against `timeoutMs`. The lock wait
   has its own limit, `AVGEN_GPU_LOCK_TIMEOUT` (default 3600 s), after which the job fails `BUSY`, so a wait still
   ends. A cancel still ends it at once.

## Consequences

- A `job.wait` can now block longer than `timeoutMs` when another process holds the GPU; that is the point. A client
  that wants to report progress meanwhile reads `job.status` or the progress notifications.
