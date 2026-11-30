# ADR-2204: the view domain -- what the viewport draws is session state

- Status: Accepted (2026-11-30), eng/115-draft-session (Parallel Engine Programme, Agent 1; Stage A report §3.5)
- Builds on ADR-2200 (the Draft view), ADR-2167/2176 (the show and its reasons), ADR-2153 (the Session).
- Code: `src/api/view_host.hpp` (`ViewHost`, `ViewState`, `ViewRequest`, the refusal rule), `src/api/view_tools.cpp`
  (`view.get_state`, `view.set_mode`), `src/api/session.{hpp,cpp}` (`Host::view()`, `LocalHost::setViewHost`, the
  `viewport` requirement), `src/api/engine_host.hpp`, `src/ai/tool_api.hpp` (`kToolRequirements`),
  `src/app/application.{hpp,cpp}` (`StudioViewHost`, `applyView`, `enforceViewForShow`)
- Tests: `tests/unit/test_api_view.cpp` (`[adr2204]`: A8a, A8c, overrides)

## Context

Since ADR-2200, Studio can draw Draft. Nothing outside Studio could ask for it or read what it was doing. The view is
also not project data: it must never mark a project dirty, join a transaction, or survive a reload.

## Decision

1. **Two session-class tools.** `view.get_state` (read) and `view.set_mode {mode, features?, clock?}`. They act on
   the host's live viewport only. They never bump the project or scene revision and never mark the project dirty.
2. **A host seam.** `Host::view()` returns a `ViewHost`, or null when the host has no viewport. Studio's
   `Application` implements it (`StudioViewHost`) and hands it to its `LocalHost`, as it does the show facts.
   `avgen serve`, `avgen call` and `avgen mcp` have none. There, both tools are `available: false` with
   "this host has no viewport", through a new requirement, `viewport`.
3. **The report** is the badge's source: `mode`, `reason` (null, `requested`, `output open`, `share open` or
   `performance mode`), `features[]` (only features the scene uses, only rows not at Full), `clock`, `available` and
   `declared[]` (every declaration with the treatments it implements, for an override menu).
4. **An audience sees the final picture.**
   - `view.set_mode draft` is refused with `FAILED_PRECONDITION {field: "show", reasons}` while the show has a
     reason: an output, a share or performance mode (ADR-2176's `ShowState`, read, never recomputed).
   - `full` is always accepted.
   - Opening an output while in Draft forces Full on that frame, with the show's reason as the view's `reason`
     (`Application::enforceViewForShow`, in the frame loop beside `updateShow`).
5. **Overrides** are checked against the declarations. An unknown id, or a treatment the feature does not implement,
   gives `INVALID_ARGUMENTS {field: "features.<id>"}`, and nothing is applied.
6. **The parked clock.**
   - Entering Draft with the transport parked sets the time policy to `clock` (default `frozen`). It touches only a
     parked policy (StoppedFrozen or StoppedAmbient), so playing is unchanged.
   - Leaving Draft restores the policy that was in force before entry, from the parked time, with no jump.

## Consequences

- An agent can put Studio in Draft, read exactly what it is not drawing, and is refused while an audience is
  watching.
- A headless host still gets Draft stills through `render.capture view: "draft"` (ADR-2206).
- A8b (opening an output forces Full) is implemented in `Application`. Its rule is unit-tested
  (`forcedViewReason`). A Studio-level GPU test is still to be written.
