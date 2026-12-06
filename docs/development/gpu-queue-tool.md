# The GPU queue tool (`tools/avgen-gpu-queue`)

Terminal only. It reads and drives the shared GPU lock without changing it: `tools/gpu-lock.sh` and
`src/api/gpu_lock.cpp` are untouched (ADR-2392). Everything lives in `${TMPDIR:-/tmp}`, the same directory the lock uses.

## For the owner

```sh
tools/avgen-gpu-queue                 # status: who holds the GPU, who is queued, estimated times (read-only)
tools/avgen-gpu-queue watch           # the same, redrawn in place every 2 s (full screen, like top); q or Ctrl-C quits (read-only)
tools/avgen-gpu-queue pause           # let the current job finish, then hold the GPU until resume (non-destructive)
tools/avgen-gpu-queue force-pause     # pause AND freeze the current job with SIGSTOP (DESTRUCTIVE)
tools/avgen-gpu-queue resume          # continue anything frozen, release the pause; the queue carries on in order
tools/avgen-gpu-queue kill holder     # kill the running job (asks y/N; --yes skips); also: kill <ticket|pid>
```

- **status** shows the holder (agent, pid, command, elapsed, whether it is frozen), then the queue in the order it is
  served: interactive tickets (a Studio show) first, then everything else by ticket number. Each job gets an
  **estimated** duration and a cumulative ETA. The estimates are rough heuristics, not measurements: a full
  `avgen_tests` about 47 min, a full `avgen_render_tests` about 65 min, a filtered run about 3 min; for a hold script
  the lines naming those binaries are summed; anything else (a render, a python trial) is `unknown`, and every ETA
  behind an unknown job is unknown too.
- **pause** never interrupts anything. It takes an interactive (`.i`) ticket, so it is served next after the current
  holder and ahead of queued jobs, waits for the holder to end, then takes the lock the way the protocol does and holds
  it. Queued agents keep waiting (their timeouts are long). A Studio show queued ahead of it is served first.
- **force-pause** is `pause` plus a SIGSTOP of the holder's whole process tree (the wrapper, its children, the test
  binary). **A stopped run's timing-sensitive results are not evidence, and its agent may need to rerun.** The stopped
  pids are in the state file, the action in the log.
- **resume** sends SIGCONT to what force-pause stopped (only if the pid is still the same command), then stops the
  background holder, which removes its own lock and ticket. The queue continues where it left off.
- **kill holder** kills the child binary first, then the wrapper (signalling only the wrapper leaves the binary running
  with the lock held), then checks the lock is released and reclaims it if it names a dead pid. **kill `<ticket>`**
  (the number, as status prints it) kills a queued job so its ticket is pruned. It refuses anything not in the lock or
  the queue.

Files: `avgen-gpu.owner-pause` (state, JSON), `avgen-gpu.owner-actions.log` (one line per action: time, action, pids,
agent) in `${TMPDIR:-/tmp}`.

## How it works

The owner pause is a detached `python3 -I tools/avgen-gpu-queue __hold` process. Its name contains `avgen`, which is
what makes its `.i` ticket live (`ticket_alive` in the script, `ticketAlive` in the engine): do not rename the file.

## Tests

`tests/tools/test_gpu_queue_tool.sh` (run it directly: `bash tests/tools/test_gpu_queue_tool.sh`; CPU-suite wiring is a follow-up) works in a private `TMPDIR` with fake
holders and waiters under a copy of `gpu-lock.sh`; it never touches the real lock.
