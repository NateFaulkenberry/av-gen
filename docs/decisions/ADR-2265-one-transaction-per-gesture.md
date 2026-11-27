# ADR-2265: One explicit transaction per continuous gesture

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `ui/session/gesture_transaction.*`

## Context

A slider drag that writes every frame leaves one undo entry per frame, and a panel that writes its own drag
handling gets Esc and focus loss wrong.

## Decision

`GestureTransaction`: press is `transaction.begin`; each frame at most one call per target, the latest value, sent at
the client's `beginFrame` inside the transaction; release flushes and commits (one `EditHistory` entry through the
history sink); Esc rolls back; a gesture destroyed open rolls back; a commit that fails rolls back rather than leave
the session's one transaction open.

## Consequences

- The press costs a whole-document snapshot today (about 68 ms on a large scene); E40 removes it without a change here.

## Revisit triggers

- E40 (`transaction.begin {scope: "values"}`).
