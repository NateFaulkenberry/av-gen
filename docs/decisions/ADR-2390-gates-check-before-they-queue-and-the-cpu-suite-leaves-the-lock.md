# ADR-2390: gates check before they queue, log durations, take a main reference once, and the untagged CPU suite leaves the lock

- Status: Accepted (2026-12-06), eng/test-speed. Owner-approved from `117-test-speed/SUGGESTIONS.md` (queue waits had a
  median of 4.3 h; the CPU suite was 47 minutes of every hold; engine gates spent 60 to 110 minutes re-testing main).
- Code: `tools/gate/preflight.sh`, `run-binary.sh`, `slowest.py` (step 1); `cpu-suite.sh`, `framework_probe.c`, `probe-report.py`, the `[needs-lock]` tags, `catch2_run.py --tmp-base` (step 2); `mainref.py`, `ref-renders.json`, `gpu-suite.sh` (step 3)
- Tests: `tests/tools/test_gpu_lock_interop.sh` (`[gpulock][adr2390]`), `tests/tools/test_gate_tools.py` (`[gate][adr2390]`)
- Docs: `docs/testing.md`, "Forty-four ways", entry 44

One ADR, three steps.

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

## Step 2: the untagged CPU suite leaves the lock

### Context

The rule rested on one trial each way on 2026-09-21 (a SIGTRAP in the video writer; a determinism hash that differed)
with the mechanism "not established". The CPU suite was 47 minutes of every hold.

### Decision

- 74 of 5,335 CPU cases carry `[needs-lock]`: the video writer (15), `[device]` (14), CoreAudio capture (3),
  `[performance]` (33), `[perf]` (4) and four more with wall-clock ceilings (motion database scale and IO, two API job
  cases). Not tagged: `[timing]` (effect-timing semantics, no wall clock) and benchmark-only cases (none read a clock).
- `avgen_tests` links no GPU library: `otool -L` shows no Metal, `nm -u` no wgpu/MTL/Dawn symbol, and no source creates a
  device. A DYLD probe (`framework_probe.c`) logs the watched framework calls for a runtime check.
- Control trial, one hold, 2026-12-06: the 101 GPU determinism cases (51,216 assertions) and the Liminal/Cel/ARL md5s were
  identical alone twice and beside the 4-shard CPU suite twice. The unlocked shards first failed 35 control-plane cases
  and segfaulted once: the cause was a shard TMPDIR over the 104-byte `sun_path` limit (diagnosed in a second hold:
  plain exit 0; long TMPDIR 35/35 failed; short TMPDIR with the probe exit 0; 4 shards, short path, no probe: 5,261 ran, 0
  failed, 0 crashes). Shards now take a short TMPDIR (`cpu-suite.sh` makes `/tmp/avts.X/N/`; `catch2_run.py --tmp-base`,
  warning above 48 characters).
- `tools/gate/cpu-suite.sh unlocked` (no ticket, nice 10, 4 shards) and `locked` (refuses outside gpu-lock) replace the
  47-minute single process in a gate; `plan` refuses unless unlocked + `[needs-lock]` = the default set.
- `tools/gpu-lock.sh`: only its header comment changed (installed by rename). The ticket format and lock path are
  untouched and the unlocked lane takes no ticket, so old and new copies queue fairly: a frozen copy of the previous
  script alternates with the current one in `tests/tools/test_gpu_lock_interop.sh`.

### Consequences

- A UI gate's hold falls from about 55 minutes to the `[needs-lock]` cases plus the targeted GPU cases (measured in the
  branch gate); an engine gate loses 47 minutes.
- The unlocked shards load the machine for others (niced; 4 processes). A wall-clock failure in an unlocked run is re-run
  alone in a hold. The 2026-09-21 mechanism is still unexplained; the trial shows it is not triggered by this pairing.

## Step 3: a main reference record

### Decision

- `tools/gate/mainref.py` keeps one record per (full main commit, build config) in `~/Library/Caches/avgen-ref/`
  (`AVGEN_REF_CACHE`; refused inside any checkout): main's known failing case names for the GPU and CPU suites (a
  filtered GPU record answers only its own filter) and the md5 of every frame of each standard render
  (`ref-renders.json`). Frames and assets are never stored; the cache is local.
- Created lazily by the first gate that needs a part, inside its hold (`ensure`/`compare` refuse outside gpu-lock), from
  a tree that passes the pre-flight; a render is taken twice and recorded only if byte-stable. A gate then renders only
  its head and compares (`compare`, `failures`). Invalidation: `invalidate`, `ensure --refresh`, or delete the directory.

### Consequences

- An engine gate stops re-running main's GPU suite (about 63 minutes) and main's render arms.
- A record is a claim about one binary on one Mac; the key includes the commit, build type, compiler, `AVGEN_*` switches,
  macOS, CPU and GPU model.

## Amendment (2026-12-07): the unlocked suite waits for a slot and for the load

On 2026-12-07 about a dozen agents ran unlocked sharded suites and builds at once: the load average reached 76 to 135 on
12 cores. Wall-clock cases failed that passed alone 3 out of 3, every run took about twice as long, and each false
failure cost a re-run. An overloaded machine does not finish more work; it finishes the same work later and less reliably.

- `cpu-suite.sh unlocked` now sources `tools/gate/cpu-throttle.sh` first. At most 2 unlocked suites run machine-wide
  (`AVGEN_CPU_SUITE_SLOTS`); a slot is a directory under `/tmp/avgen-cpu-slots` made with `mkdir` and holding its owner's
  pid, and a dead owner's slot is reclaimed. With its slot, a run waits while the 1-minute load average is above the core
  count (`AVGEN_CPU_LOAD_MAX`).
- A run that has waited 60 minutes for the load (`AVGEN_CPU_WAIT_MAX_MIN`) goes ahead and prints a warning: a busy machine
  delays a gate but never starves it, and a wall-clock failure in such a run is re-run alone before it is believed.
- `AVGEN_CPU_THROTTLE=0` turns both rules off. The `locked` mode is unchanged: the GPU lock already serialises it.
- A gate's wait shows in its log as `cpu-throttle:` lines. The rule reaches a branch when it is rebased onto this commit;
  older worktrees run their own copy of the script.
- Checked by `tests/tools/test_cpu_throttle.sh` ("[gate][cputhrottle]").
