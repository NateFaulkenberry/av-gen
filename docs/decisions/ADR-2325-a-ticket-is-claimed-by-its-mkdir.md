# ADR-2325: a ticket is claimed by its mkdir

- Status: Accepted (2026-12-02), eng/gpu-lock-ticket-claim (the coordinator's follow-up to the queue-test hardening,
  approved with this note's kill -9 caveat)
- Code: `tools/gpu-lock.sh` (installed by rename), `api/gpu_lock.cpp` (`GpuLock::takeTicket`, `GpuLock::dropTicket`)
- Tests: `tests/tools/test_gpu_lock_queue.sh` check 8b (a waiter TERMed between its claim and its pid, held there by
  the test hook `AVGEN_GPU_LOCK_TEST_CLAIM_PAUSE`); `tests/unit/test_api_jobs.cpp` `[gpulock][adr2325]`

## Context

A waiter takes its place in the queue (ADR-2300 and the FIFO script) by `mkdir` of the next number, then writes
`holder`, `since` and, last, `pid` (whole, by rename). A ticket with no `pid` is treated as a newcomer for
`UNOWNED_GRACE` (30 s) and only then pruned. The script installed its traps, and recorded the ticket as its own, only
after the pid was written, and a waiter dropped a ticket only while its `pid` named it. So a waiter stopped by INT or
TERM between the `mkdir` and the `pid` write left a pid-less ticket that the queue honoured for 30 s.

## Decision

- **The `mkdir` is the claim.** The script sets `TICKET` the moment its `mkdir` succeeds, with its INT, TERM and EXIT
  traps already installed; the C++ lock records `ticket_` right after its `mkdir`.
- **A ticket is dropped while its `pid` is ours or still absent.** The directory is ours by construction: nobody else
  can have made it. A ticket naming another pid (pruned and reused by someone else) is theirs and is left alone.
- **No protocol change.** Names, files and the order of writes on disk are as before, so every deployed copy of the
  script and every engine build interoperate unchanged.
- **A test hook** (`AVGEN_GPU_LOCK_TEST_CLAIM_PAUSE`, read only by the script) holds a waiter in the window while the
  named file exists, so the test can stop it there deterministically.

## Consequences

- An INT or TERM in that window now removes the ticket at once; the queue does not stall.
- **A `kill -9` in that window still leaves a pid-less ticket** for the 30 s grace: no trap runs on SIGKILL, and only
  time can tell a dead claimer from one about to write its pid. That is accepted.
- An edge left as it was: if a waiter were held in the window for longer than the grace (stopped, not killed), its
  ticket could be pruned and the number taken by another newcomer, which it would then remove at exit while that one
  is itself still pid-less. That needs a process frozen for 30 s in a window of a few instructions; not worth a
  protocol change.
