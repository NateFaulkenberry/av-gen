# ADR-2292: the kit's components, and their decisions tested without ImGui

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M2; plan sections 6 and 7.1)
- Code: `ui/kit/widgets.*`, `ui/kit/kit_logic.*`

## Context

Every panel drew its own chips, disabled states, empty states and errors, each a little differently, and the rules
behind them (which status item to drop, how a toast fades, whether a modal may open) were only checkable by looking.

## Decision

1. **Components** (`ui/kit/widgets`): `chip`, `gatedMenuItem` and `gatedButton` (a gate's five states drawn one way:
   hidden, locked with a glyph and the reason, disabled or busy with the reason and "try again when..."),
   `emptyState`, `errorBlock` (message, recovery, code and JSON pointer), `segmented`, `monoText`.
2. **Decisions** (`ui/kit/kit_logic`, ImGui-free and tested): the region plan per size class (compact under 1600 pt,
   regular to 2200, wide above; 264/304, 288/344, 320/380 pt sides; the left then the right collapses to a 36 pt
   rail before the canvas drops below 720 pt), status-bar fitting (least important first), the 120 ms toast fade,
   and `ModalPolicy` (one app-modal at a time, none over Perform).

## Consequences

- The property row, virtualised list and tree rows and the image cache are not in this pass: the shell does not need
  them, and their first users (A3, A5) define them with the kit in their phases.

## Revisit triggers

- A second component doing what one of these does.
