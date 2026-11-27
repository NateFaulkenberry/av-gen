# ADR-2268: The operator session beside the assistant's, and the shared store

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `ui/session/operator_session.*`, `ui/studio/store.*`, `app/application.*` (`initOperatorSession`, `serviceOperatorSession`)

## Context

Decision O1: the person's session and the assistant's are separate (one explicit transaction each; one job table
each) and share one undo history. Plan section 7.2 ratified the store's slices.

## Decision

1. Studio creates `avgen-studio-ui` (`ClientKind::Studio`, live policy) on its EngineHost beside the assistant's, with
   an `EditHistoryTransactionSink` over the same `EditSystem`. Writes: the open project's folder and `~/Documents/AV Gen`
   (named as a root, created on first use). Reads: the assistant's read roots. Dialog-chosen folders wait for U-2.
2. Each frame, after the host queue is pumped: the client's `beginFrame`, the poller, the store (`applyInfo`, the
   engine's project generation), the job feed. Torn down before the control plane.
3. `StudioStore`: session, show, jobs, availability, notifications, workspace (the one `SceneSelection` and
   `InspectedSubject`, reset when the project generation moves), agents and prefs; data and update functions only.

## Consequences

- One undo history across the person and the agents; panels read one store.

## Revisit triggers

- U-1 (write lease) and U-2 (dialog grants) landing in the engine.
