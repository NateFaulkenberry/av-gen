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

## Amendment (A1b, 2026-12-06): the degraded banner is keyed on the engine's asset-root report

ADR-2208's report (`session.info.project`, `project.get_state`, `project.refresh_assets`) replaces the draft reading in
point 2.

- Degraded is the report's `degraded` (`unresolvedCount > 0` or `assetRootState` `unwritable`). Studio computes the same
  sum only when an engine sends the parts without the flag. The open's own `unresolved[]` no longer decides anything,
  so the report and the banner cannot disagree after a fix.
- A `missing` assets folder is said only when a broken reference is to a file inside it (2027-01-01): a project that
  needs nothing from it gets no line.
- The banner has one sentence per root state (`none`, `missing`, `unwritable`) and, when files are broken, "N files
  are missing"; Overview lists each broken reference with its reason (`missing`, `undecodable`, `refused`).
- `external[]` and `unmanaged[]` are information: Overview lists them (counts and the first 50 paths) and they never
  raise the banner.
- The open's free-text warnings keep their separate "N warnings when this project opened" banner, shown when the
  project is not degraded, and are still listed in Overview.
- "Check again" on the banner calls `project.refresh_assets` (read-only, no revision bump). Its answer overlays
  `session.info` until the project's revision or generation moves, because the call bumps no revision and the next
  `session.info` would otherwise put the stale answer back.
- `session::ProjectView` carries the report verbatim (`assets`); before this, the typed view dropped it and the
  application state never saw it.
- Out of scope here: bundling external files into the project and import destinations.

### Note (A1b follow-ups, 2026-12-06)

- A broken file listed in the report's `unresolved[]` is shown once. The engine also writes a free-text warning for it
  ("audio: ...", "scene: ...", "environment: ..."); Overview drops that line when it opens with the loader's prefix for
  the entry's kind and names the entry's path. Other warnings, including ones with the same prefix for another file,
  stay. The match is on kind and path, not on the sentence.
- A file that exists but cannot be decoded already arrives as `reason: "undecodable"` (ADR-2208 §4), so no engine work
  was needed. Overview words it "can't be read" (with the loader's message), apart from "not found" for a missing file.
