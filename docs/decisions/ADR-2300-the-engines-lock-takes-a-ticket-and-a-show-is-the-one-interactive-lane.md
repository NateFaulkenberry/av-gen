# ADR-2300: the engine's lock takes a ticket; a show is the one interactive lane

- Status: Accepted (2026-11-29), eng/gpu-lock-queue-cpp (GPU lock phase 2; 115-parallel-engine/13-gpu-lock-fifo,
  PHASE2-PLAN.md, approved by the coordinator)
- Code: `api/gpu_lock.{hpp,cpp}` (`GpuLock::Priority`, `cancel`, `setPriority`, `ticket`, `queuePathFor`;
  `processCommand`, `parseGpuTicket`, `scanGpuQueue`), `api/engine_host.{hpp,cpp}` (jobs Normal, `updateShow`
  Interactive, `cancelJobTicket`), `tools/gpu-lock.sh` (installed by rename)
- Tests: `tests/unit/test_api_jobs.cpp` (`[gpulock][adr2300]`), `tests/tools/test_gpu_lock_queue.sh` checks 9-13
  (driven by the test-only `tests/tools/gpulock_probe.cpp`, `avgen_gpulock_probe`, and the frozen phase-1 copy
  `tests/tools/fixtures/gpu-lock-phase1.sh`)

## Context

Phase 1 (2026-11-28) put a ticket queue in front of `tools/gpu-lock.sh`'s `mkdir` lock: a waiter tries the lock only
while its ticket is the lowest live one. The engine's own `GpuLock` (EngineHost render jobs from `avgen serve`/`call`
and Studio's Render panel, `--render`, `--hybrid`, the show hold) took no ticket, so it raced the head of the queue
every time the lock freed. A Studio show is also a different kind of waiter: somebody is watching it, and it should
not queue behind a two-hour suite.

Every deployed copy of the phase-1 script treats a ticket as live only while its pid is a `gpu-lock` process. Plain
numbered tickets written by C++ would be pruned as dead by every one of those copies: the engine would lose its place
over and over, which is worse than racing.

## Decision

1. **The engine's tickets use names a phase-1 script never reads.** `NNNNNNNNNN.e` for a Normal waiter,
   `NNNNNNNNNN.i` for an Interactive one. The phase-1 filter is `^[0-9]{10}$`, so against an old copy nothing
   changes: the engine races, as before. The `mkdir` directory stays the only mutex, so mutual exclusion never
   depended on any of this.
2. **One number space.** The new script and the C++ lock both take the next number above every ticket of any kind
   (and skip a number another kind already has), so arrival order across kinds is real.
3. **Head.** The lowest live `.i` ticket; else the lowest live plain or `.e` ticket (by name in C collation, so a
   plain ticket goes before a suffixed one of the same number). Interactive goes ahead of normal tickets, behind
   earlier interactive ones, and never pre-empts a holder: the show still runs beside a holder it cannot displace (the
   ADR-2167 policy) and gets the lock next.
4. **Liveness per kind.** Plain: the pid is alive and its command line contains `gpu-lock` (unchanged). `.e`/`.i`: the
   pid is alive and its command line contains `avgen` (avgen, Studio, the test binaries, the probe). A dead or
   recycled ticket is pruned by whoever finds it, only while its `pid` file still names that pid; a pid-less one
   after the same 30 s grace as before. The C++ side reads the command line the way `ps -o command=` does
   (`KERN_PROCARGS2`); an unreadable one counts as dead in both implementations. Its own ticket is always live to it.
5. **The C++ waiter.** A newcomer that finds someone live queued ahead of it in its lane (any live ticket for Normal,
   a live `.i` for Interactive), or whose one attempt finds the lock busy, takes a ticket (`mkdir`; `holder`,
   `since`, then `pid` whole by rename) and answers Busy. Later rounds try the `mkdir` only while its ticket is head;
   otherwise they only read who holds it. Acquired drops the ticket; `release()`, `cancel()` and the destructor drop
   it. A lane change (`setPriority`) drops a ticket of the other lane. HeldByAncestor is checked first and takes no
   ticket, so `gpu-lock.sh avgen serve ...` never queues behind its own parent. If its ticket disappears (pruned by
   someone who could not read it as alive), it takes a new one at the back rather than waiting with none.
6. **Priority is in code, never the environment.** Only `EngineHost::updateShow` passes Interactive. Render jobs
   (API and Studio's Render button alike), `--render`, `--hybrid` and the rest stay Normal. No variable selects the
   interactive lane, so an agent cannot opt into it. No "short" lane.
7. **EngineHost.** One `GpuLock` serves both a job and the show: a job sets Normal before its attempt, the show
   Interactive before its. A job that stops waiting (cancelled before it started, or timed out on the lock) cancels
   its Normal ticket; a show that ends without having got the lock cancels its interactive one.
8. **The script** (installed by `mv`, never edited in place): the next-number scan and `head_ticket` learn `.e`/`.i`
   with per-kind liveness, and `--status` lists the queue in the order it is served, marking `engine` and
   `interactive`. Everything else is unchanged.

## Consequences

- A queued suite now waits for an engine render queued before it, and a show waiting for the lock is served before
  every queued suite and job.
- A job paused for a show loses its queue place (its Normal ticket is dropped when the show takes the interactive
  lane) and queues again at the back when the show ends. It had stopped rendering for the show anyway.
- Two waiters of different kinds can, in a race, end up with the same number. Both implementations order them the
  same way (plain first), so the queue is still a total order.
- Until a worktree rebases onto the new script, its copy ignores `.e`/`.i` tickets and can race the engine; mutual
  exclusion is unaffected.

## Rejected alternatives

- **Plain numbered tickets from C++.** Every deployed phase-1 copy would prune them as dead.
- **The Render button interactive too.** A render is a job; only a show has an audience waiting.
- **An environment variable for the lane** (`AVGEN_GPU_PRIORITY`). Anything that can set it would; the lane would
  stop meaning anything.

## Revisit triggers

- A second kind of audience-facing hold appears (a live output that is not a show).
- Every copy of the script in use has rebased, and the race against old copies can be written off.
