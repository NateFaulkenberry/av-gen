# ADR-2392: the owner's pause rides the interactive lane, and the tool is terminal only

- Status: Accepted (2026-12-06), tools/gpu-queue-tool
- Code: `tools/avgen-gpu-queue` (new). `tools/gpu-lock.sh` and `src/api/gpu_lock.cpp` are NOT changed.
- Tests: `tests/tools/test_gpu_queue_tool.sh` (run directly; CPU-suite wiring is a follow-up)

## Context

The owner wants to see what the shared GPU lock is doing and to pause, force-pause, resume or kill it, on the
condition that the lock does not change (the script is installed by rename and running copies are never edited; the
engine's lock interoperates with every deployed copy).

## Decision

- **The owner pause is an ordinary interactive waiter.** It takes a `NNNNNNNNNN.i` ticket (ADR-2300): the head is the
  lowest live `.i`, so it is served next after the current holder and ahead of queued jobs, and it never pre-empts the
  holder. When it is head it takes the lock exactly as the protocol does (`mkdir`, then `pid` by `mv`) and holds it
  until `resume`. No protocol edit; every existing script copy and engine build honours it already.
- **The holder process is the tool itself,** `python3 -I tools/avgen-gpu-queue __hold`. A `.i` ticket is live only while
  its pid is alive and its command line contains `avgen`; the tool's name is chosen for that.
- **Force-pause is pause plus SIGSTOP** of the holder's process tree; resume SIGCONTs only processes whose command
  still matches what was stopped. Kill signals the children first and the wrapper last, because a TERM to the wrapper
  alone leaves the binary running with the lock held; a frozen process is sent CONT after TERM so it can act on it.
- **Estimates are heuristics and labelled as such** (47 min a full `avgen_tests`, 65 min a full `avgen_render_tests`,
  3 min a filtered run; hold scripts summed; otherwise unknown).
- **No web GUI.** A local web server with kill buttons is reachable by any local page or process (a browser tab can
  POST to localhost; any process can connect), so a button that kills a GPU job or freezes a render must not exist
  there. Terminal only, run by the owner.

## Consequences

An old copy of `gpu-lock.sh` ignores `.i` tickets (its filter is `^[0-9]{10}$`), so it can win the `mkdir` at the
instant the holder releases, ahead of the owner pause; once the pause holds the lock it cannot. A running tool process
can be killed with -9, leaving a held lock that the stale-lock reclaim frees (its pid is dead). An owner pause waits
behind any `.i` ticket numbered before it.

## Amendment (2026-12-07): a hold script that renders reads "unknown"

`status` priced a hold script by summing only the test-binary runs its lines name. An R5 gate whose real work was app
renders, md5 renders and live profiles read "~12 min" and held the GPU for 1 h 50 m. Now:
- A script that also runs the app (`src/avgen`, `--render`, `--live-profile`, `--capture-ui`) or Blender reads
  **unknown**. The holder line says why and gives the priced test runs as a floor ("its test runs alone ~12 min"); the
  queue's est. column shows the floor as `>12 min`.
- A test run inside a `for`/`while`/`until` loop runs an unknown number of times: unknown, with that run counted once
  in the floor.
- The gate tools are priced as themselves: `tools/gate/cpu-suite.sh locked` as a filtered run (the `[needs-lock]`
  cases), the unlocked suite as a full CPU run, `tools/gate/gpu-suite.sh` as a full render run.
