# ADR-2390: gates check before they queue, log durations, take a main reference once, and the untagged CPU suite leaves the lock

- Status: Accepted (2026-12-06), eng/test-speed. Owner-approved from `117-test-speed/SUGGESTIONS.md` (queue waits had a
  median of 4.3 h; the CPU suite was 47 minutes of every hold; engine gates spent 60 to 110 minutes re-testing main).
- Code: `tools/gate/preflight.sh`, `tools/gate/run-binary.sh`, `tools/gate/slowest.py` (step 1)
- Docs: `docs/testing.md`, "Forty-four ways", entry 44

This ADR grows one section per step. Step 1 is below; steps 2 and 3 add their own sections in their own commits.

## Step 1: a pre-flight before the ticket, and durations in every gate log

### Context

The queue is the sum of the holds. In the gate logs, at least three whole holds were spent on a tree whose assets were
not linked (238, 286 and 247 skipped cases), and others on a binary that was not the head the gate meant to test.
Every one of those is knowable in seconds without the GPU. And no full gate log held a per-case duration, so nobody
could say which cases make a hold long.

### Decision

- `tools/gate/preflight.sh --tree T [--expect-head SHA]` runs before a gate takes a ticket. It takes no lock and uses
  no GPU. It refuses (exit 3, one line per failed check) unless: the tracked files are clean; HEAD is the expected
  head; `avgen_build_info.hpp` says the binary was built from HEAD with a clean tree; `ninja -n` has no compile or
  link left and no `CMakeLists.txt` is newer than the configured build; every file in `tools/ci/test-assets.list` is
  present, no link under `assets/` or `examples/` dangles and the build-generated groove is a real file; and a smoke
  subset (`[core] [json] [hash] [help]`, about a hundred cases, under a second) passes.
- The skip count cannot be predicted from `--list-tests`; a skip is a decision made at run time. The pre-flight checks
  the inputs the skips come from, and the skip count after the run stays a check (29, plus the one expected failure).
- `tools/gate/run-binary.sh LOG BINARY [args]` always passes `-d yes`, appends `BINARY_EXIT=<n>`, prints the binary's own
  exit and verdict and the ten slowest entries. `tools/gate/slowest.py LOG...` lists the N slowest entries of any
  Catch2 log (several logs merge, for shards). `tools/ci/catch2_run.py` already passed `-d yes`.

### Consequences

- A gate whose tree is wrong dies in 15 to 45 seconds instead of after a queue wait and a suite.
- The first full gate logs with durations answer which cases make the CPU and GPU suites long.
- Nothing about `tools/gpu-lock.sh` or its on-disk protocol changes in this step.
