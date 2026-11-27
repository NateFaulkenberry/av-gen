# ADR-2263: Gates: the three refusal kinds, and the availability cache

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `ui/session/gates.*`, `ui/session/availability.*`

## Context

Plan section 5.7: "not supported", "not permitted" and "unavailable or busy" must look the same everywhere, and a
refused call must never be re-queued.

## Decision

1. `gateFor(facts, lastBusy, overlay)` is pure: unsupported is **Hidden**, not permitted **Locked** (`deniedReason`),
   unavailable **Disabled** (`unavailableReason`), the live overlay or a BUSY returned after the gate said Enabled
   **Busy**, otherwise **Enabled**. `combine` takes the worst of several.
2. `AvailabilityCache` builds its table from `session.info.tools.unavailable[]` and `.notPermitted[]` (already in every
   poll) only when the show, the project state, the revisions or the project generation move. A BUSY mark lasts until
   the next info tick. "Supported" is the session's registry; `unsupportedTools` must be empty at start-up.

## Consequences

- No per-frame availability work; the reasons shown are the engine's own words.

## Revisit triggers

- E36 (blocker codes): reasons become codes, the mapping stays.
