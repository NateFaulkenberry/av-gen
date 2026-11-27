# ADR-2273: The application state is derived from engine facts

- Status: Accepted (2026-11-27), ui/114-project (Studio UI overhaul, Phase B, specialist A1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `ui/studio/app_state.*`

## Context

A1 section 4.6 lists the application states: booting, Home, opening, open clean or dirty, degraded, example,
read-only, failed, closed from elsewhere, saving, show active, Perform, busy. Several coexist.

## Decision

`deriveAppState(session.info, StudioFacts)` is a pure function. From the engine: project state, file, folder,
writable, hasComposition; `revisions.dirty`; `show.active`, reasons, remaining seconds and the GPU lock. From Studio
only what the engine cannot know: compiling, an open in progress and its stage, the last open's answer, a save in
flight or refused, who closed the project, the example index's files, a scratch `--audio` run, Perform, active jobs
and agent tasks. It returns the phase (Booting, Home, Opening, Project), the coexisting flags, the sheets and notices,
the banners in a fixed order (Scratch, Read-only, Example, Degraded) and a gate with its reason for New, Open, Save,
Save As, Close and Import.

1. Nothing the engine reports is inferred: dirty is `revisions.dirty` and never true for an untitled session (D5); a
   show is `show.active`, never "the transport is playing"; degraded is the producing open's warnings and
   `unresolved[]`.
2. Programme 115's asset-root fields (`project.degraded`, `assetRootState`, `unresolvedCount`, `externalCount`,
   `assetRoot`) are read when the engine sends them and are absent otherwise. Nothing computes them from paths.
   Degraded is the engine's `degraded` flag or a root state other than "ok", never `unresolvedCount` alone: an
   external file is not a missing one.
3. New, Open, Close and Import are refused during a show or Perform, and while an agent task works (plan O2). Save
   stays allowed in both cases, because it writes no picture (orchestrator decision, 2026-11-27).

## Consequences

- The shell's chrome and Home read one value per frame and decide nothing themselves.

## Revisit triggers

- The one-writer rule in Phase C1 may refuse Save while an agent task works.
