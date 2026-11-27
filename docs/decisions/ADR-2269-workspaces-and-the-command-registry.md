# ADR-2269: The workspace registry and the command registry

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `ui/shell/workspaces.*`, `ui/shell/commands.*`

## Context

Plan section 3 names Home, six workspaces and Perform; shortcuts today are ad hoc (bare O, S and E open dialogs; E
is also Rotate).

## Decision

1. `WorkspaceDef` registry: Home (a state), Overview, Create, Inspect, Edit, Render, Advanced (Cmd+1..6, each with its
   own dockspace id and labelled empty state), Perform (a mode, disabled until Phase F). Advanced alone hosts the
   legacy panels. Availability rules (no project, show, manual-only) and a landing hook for A1 with plan section 3's
   defaults.
2. `CommandRegistry`: `{id, label, category, keys, scope, tools, gate, liveSafe, run}`. Scopes Global, Viewport,
   Panel and Text overlap when equal or either is Global; `add` refuses a chord already bound in an overlapping scope
   and a typing key in Global scope. Dispatch: Text, the focused panel, the viewport, then Global. During a show a
   command that is not live-safe is Busy. A palette search over commands.

## Consequences

- Menus, the palette and shortcuts bind commands by id in M2.

## Revisit triggers

- Perform (Phase F).
