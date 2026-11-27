# ADR-2266: session.info every 250 ms, and reads keyed on revisions

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `ui/session/info_poller.*`, `ui/session/read_cache.*`

## Context

A panel that re-reads the engine every frame makes Neon Dreams-scale scenes unusable; `session.info` measured
0.25 ms or less.

## Decision

1. `InfoPoller`: one `session.info` every 250 ms; every 100 ms for a second after the client's own mutation or while a
   job runs. Its epoch moves only when `revisions.project`/`scene` or the project moves.
2. `ReadCache`: reads keyed on tool and arguments, refetched on the scene revision (structure), the project revision
   debounced by 250 ms (values) or only another project (`OnOpen`); another project drops every entry; the stale value
   is shown while a refetch runs; a refused read is not retried until the revisions move.

## Consequences

- A steady project costs one session.info per 250 ms and no other read.

## Revisit triggers

- E16 replaces the timer.
