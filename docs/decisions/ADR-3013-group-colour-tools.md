# ADR-3013: Agents colour groups: timeline.color_group, and organising colours what it makes

Status: accepted

## Context

Every phase ships its agent tools with it, and the organising pass is to use colours from this phase on.

## Decision

- `timeline.color_group {group, color}`: a palette name (blue, green, orange, violet, yellow, teal, rose, slate),
  `"#rrggbb"`, or `"none"`. One undo step, Paused in a live show like the other group edits. A Claude role colours
  only groups an agent arranged (ADR-2972).
- `timeline.create_group` and a `timeline.organise` plan group take an optional `color`.
- The organising pass colours what it makes. A new top-level group takes the palette colour the fewest groups use
  (`seq::nextPaletteColor`), so groups made side by side come out different. A new nested group takes none and wears
  its parent's.
- `timeline.list_groups` reports `locked`.
- The orchestrator's context and the scene-authoring skill say to colour top-level groups apart and leave nested ones
  to inherit.

Role audit: the orchestrator and the engine agent get `timeline.color_group` with the other group edits. The art agent
does not: it has read-only tools and asset tools only (ADR-2971), and a colour is arrangement, not art direction.

## Consequences

- The person's colours are never changed by an agent; an agent's colours become the person's the moment the person
  changes the group.
