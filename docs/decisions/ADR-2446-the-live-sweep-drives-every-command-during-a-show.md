# ADR-2446: the live sweep drives every command and every tool during a show (F-11)

- Status: Accepted (2026-12-09), ui/114-f11-live-sweep
- Code: `src/ui/studio/live_sweep.{hpp,cpp}` (the judgement), `src/app/ui_script.*` (the `golive` arm),
  `src/app/application.cpp` (`stepGoLiveSweep`, `sweepFingerprint`, `serviceFrameTimeProbe`).
- Tests: `tests/unit/test_ui_live_sweep.cpp`, `tests/rendering/test_engine_host_gpu.cpp` (performance mode holds a render),
  `--ui-script golive` and the frame-time probe, run in the gate's one GPU-lock hold.
- Plan: Phase F, F-11; risk RF3.

## Context

Studio's own session is exempt from the engine's show policy (ADR-2418), so the UI's gates are the only thing between a
control and an edit while a show runs. A gate nobody wrote is invisible: nothing downstream disagrees with it. F-12 made the
gates read the catalogue's tier, which makes them uniform; it does not prove that every control goes through one.

## Decision

1. **`--ui-script golive`** starts a show the way the Go-live sheet ends (performance mode, then the Perform workspace), waits
   until the store reports the show active, and then, one command per three frames so the session's revisions are re-read:
   asks every command in the registry to run through `CommandRegistry::invoke` with the show's gate context.
2. **A command passes in one of two ways.** It is *refused*: its gate is not Enabled and says why. Or it is *show-safe*: it is
   marked `liveSafe`, it ran, and the project revision, the scene revision, the dirty flag, the one history (state id and
   depth) and the job tables (Studio's records and the store's list) are exactly as they were. A command that ran without
   being `liveSafe`, a refusal with no reason, and a live-safe command that moved anything are failures.
3. **Every catalogue tool is asked its gate** (`AvailabilityCache::gate`): a tool whose tier is not Safe must be refused with
   a reason, and `transaction.begin` with `scope = values` must stay open. Each held tool is then **called** with no
   arguments through a session the engine's policy covers (client kind `StudioAgent`, live policy): a call that succeeds is a
   failure; a BUSY refusal naming the tier is the answer; any other refusal (arguments) is counted apart.
4. **The whole sweep is compared with where it began**: no change to the project, the history or the job tables.
5. **A failed check exits the run non-zero** (`UiScript::failedChecks`). The arm is not in `all`: it starts a show and calls
   tools.
6. **Frame time** is measured by a probe in the host's frame (`AVGEN_FRAME_TIME_PROBE=<label>[:<frames>]`, and
   `AVGEN_FRAME_TIME_GOLIVE=1` to turn the show on first): the frame interval after 600 settling frames, as p50, p99, max and
   the count of frames longer than one and a half vsyncs.
7. **A held render resumes with the same hashes**: a GPU test turns on performance mode (not an output window) while a render
   runs and while another is submitted, then leaves it, and compares the frame hashes with the same render made with no show.

## Consequences

A new command, or a new tool, that can edit a show without a gate fails the sweep by name. The sweep needs a project and a
window, so it runs in the gate's GPU-lock hold, never on CI's CPU job; its CPU half (the judgement, the real command table and
the whole catalogue) is in the unit suite.
