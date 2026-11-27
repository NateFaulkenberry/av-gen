# ADR-2264: The UI's live-show rules are one table

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `ui/session/live_overlay.*`

## Context

Studio's sessions are exempt from the engine's live policy (`ClientKind::Studio`), so the UI must gate its own
controls during a show (decision O8).

## Decision

While `show.active`: the `structural` and `job` classes, non-read `project` calls, the seek and the clock step, and
the imports are **Busy** with a reason; reads and instant edits stay Enabled. It mirrors the engine's rule for other
clients, plus the imports, driven by the same annotations. It is deleted, with no shim, when E5 and E6 land.

## Consequences

- One place to audit what the UI allows during a show; a test sweeps every tool.

## Revisit triggers

- E5/E6.
