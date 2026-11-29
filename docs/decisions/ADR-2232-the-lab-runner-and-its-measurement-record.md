# ADR-2232: the lab runner and its measurement record, including unwritten timestamp slots

- Status: Accepted (2026-11-27), eng/115-labs (Parallel Engine Programme, Agent 4; Stage A report §2.5, §3.2)
- Code: `tools/labs/run.py`; `app/live_profile.{hpp,cpp}` and `app/live_profile_run.cpp`, `app/application.cpp`
  (`LiveProfileFrame::unwritten`, `LiveProfileRecord::unwrittenSlots`, the trace's `unwrittenSlots` column)
- Tests: `tests/unit/test_live_profile_unwritten.cpp` (`[adr2232]`), `tests/unit/test_live_profile.cpp` (the trace row)

## Context

Every lab and every benchmark in the programme needs the same method (60 warm-up and 200 measured frames, a fixed
quality level, interleaved repeats, GPU totals, no compile in the window, a measured noise floor) and the same record.
Agents had each written their own scripts. And one instrument fault was silently feeding budgets: on this Dawn/Metal
path a compute pass's timestamp slot comes back unwritten (the volumetrics spike: `clusters`, `vfx.inject`,
`vfx.integrate` all read 0). `FrameTimeline` already knew which slots were unwritten (`unwrittenLabels`); the live
profile reported their 0 ms as the passes' cost.

## Decision

1. **`tools/labs/run.py`** (standard library only), over public flags only:
   - `cases <lab>` renders each case through `avgen --headless --lab-case <lab>:<n> --render` and records the exit
     code (the binary's own), the sequence hash, the camera it looked through and every frame's md5;
   - `bench` and `noise` run `avgen --live-profile --mode headless` at a named quality level (`auto` is refused),
     `--warmup-frames 60`, 200 measured frames, with a discarded compile run first and the arms **interleaved** rep by
     rep; a rep that compiled a pipeline inside the window is `valid: false`;
   - the noise floor of an arm is the spread of its rep medians; a difference within twice it is no change;
   - a rep is valid only if the 1-minute load before and after it is at or under `--max-load` (default 8; coordinator,
     2026-11-28: timing on a loaded machine is not acceptance evidence), and every row records both loads;
   - every row is `avgen-lab-run/1` with pwd, HEAD, dirty count and load before and after, in `<out>/results.json`;
   - it refuses GPU work unless the machine lock's holder is itself or an ancestor (`src/api/gpu_lock.hpp`'s rule),
     so it runs under one `tools/gpu-lock.sh` hold per batch, and every row records the holder (`gpuLock`);
   - `suite cpu|gpu|both [--midi-protocol]` runs the test binaries the same way. **The CPU suite needs the lock too**
     (coordinator, 2026-11-27, reversing a one-day exemption): `avgen_tests` encodes video through the frameworks the
     GPU work uses, and run beside it has crashed and failed determinism falsely (docs/testing.md 29). There is no
     `--no-lock-check` for anything (removed 2026-11-29): renders and live profiles take the machine's mkdir lock
     themselves and, outside a FIFO hold, would jump tools/gpu-lock.sh's ticket queue. An exit 0 with no verdict line is recorded as not a pass.
     Every tag filter it passes ends in `~[.]` on each alternative (`[labs],[crowd]` -> `[labs]~[.],[crowd]~[.]`):
     Catch2 runs a hidden case whenever a filter names one of its tags, and a gate that ran an `[.investigate]` case
     read a false exit 42 (coordinator, 2026-11-28). `run.py --self-test` checks it; a CPU test runs that.
   - `suite` is the merge gate's runner (coordinator, 2026-11-28): it refuses to start without
     `build/<preset>/tools/avgen_world_preview` (test_rift generates the Rift with it; without it those cases skip),
     writes a JUnit report beside the console log, and on a full run (the whole binary, or the binary minus named
     exclusions) compares the skip count with `tools/labs/suite-reference.json` (29 CPU, 1 GPU today). More skips than
     the reference fail the run, and every skipped case is listed with its reason.
2. **Unwritten slots are reported as unwritten.** Each live-profile frame carries `unwritten` (the labels); the record
   carries `unwrittenSlots` (label, frames) in its JSON (always present, so an empty list is a statement) and a limits
   line naming them; the headless trace gains a last column `unwrittenSlots` (the count). The pass's 0 ms stays in the
   pass medians, because the intervals still partition the frame, and the limit says it is not a measurement.

3. **`run.py rt`: the Ray Tracing Lab under the runner's rules** (labs-3, agreed with the hybrid-RT agent, which owns
   the lab's content and every assertion). It runs `tools/rt_lab.py run --held` as a subprocess under the runner's
   lock check, records the load either side (the traced arm's seconds are CPU timings; above `--max-load` they are not
   evidence), folds each case's `result.json` into an `avgen-lab-run/1` row, and returns rt_lab's own exit code, 0 only
   when every check passed. `paths` skips cases 12 (a dolly; its subject is BVH reuse) and 13 (sample counts);
   `cases` plays case 14 from 0 (particles).
4. **`run.py draft`: the Draft view's acceptance numbers** (the Draft addendum §5.4), on Agent 1's Stage A instrument
   so they compare with its baseline. That means:
   - the GUI editor;
   - a committed layout fixing the canvas at 3600x1914 or 1920x1080 (`tools/labs/draft-layouts/`);
   - `--frames 260 --live-quality emergency --live-target 30 --parked-clock frozen`, plus `--play` for the playing
     arms;
   - `--profile-csv`, with rows 60-259 measured.

   The arms are A1 (parked, 3600), A2 (playing, 3600) and A3 (playing, 1080), each in Full and Draft, under the load
   check. Every run isolates the editor's preferences with `AVGEN_PREFS_DIR` in a scratch folder, and the owner's
   folder is listed (size, mtime, md5) before and after: any change fails the arm. A binary without
   `AVGEN_PREFS_DIR` (ADR-2260) or without `--view` records `available: false` with the reason; so do A4 (the switch
   hitch) and A5 ("Render this view") until `view.set_mode` and the viewport camera input land (ADR-2206).

## Consequences

- A compute pass is budgeted by amplification or a frame A/B, never by its own label (plan rule 8), and the record
  says so wherever it applies.
- The trace's column count grows by one; readers keyed by column name (the runner, `trace_stats.py`) are unaffected.
