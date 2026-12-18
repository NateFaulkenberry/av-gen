# ADR-3010: Track density: Compact, Normal and Expanded, per project and per track

Status: accepted

## Context

The Sequence panel drew every track row at one height (26 points times the vertical zoom). With hundreds of tracks a
person wants more of them in view; when inspecting clips they want fewer, taller rows. The owner decided (decision 7)
that the default lives in Studio's settings and a project may override it.

## Decision

Three densities, in points before the vertical zoom (`ui::densityHeight`):

| Density | Track row | Group header |
|---|---|---|
| Compact | 22 | 22 |
| Normal | 32 | 26 |
| Expanded | 48 | 26 |

A group header never grows past 26 points (`kGroupHeaderMax`): it holds a name, a count and an overview lane.

Where the choice comes from, strongest first:
1. a track's own height (`editor.timeline.trackDensity`, by actor id), set from its menu (Track height);
2. the project's (`editor.timeline.density`), set from the Height menu on the Find row;
3. the Studio setting (Settings > General > Workspace > Timeline track height, `general.timelineDensity`), Normal by
   default.

The project's choices are view state like the folded set: saved with the project, never an undo entry, and absent from
the file while they are the defaults.

Rows can now differ in height. `StripLanes` takes `rowOffsets` (where each row starts, then the total); `rowTop`,
`rowAt`, `rowSlotAt` and `visibleRows` read it, by binary search. With no offsets the arithmetic is the uniform one,
so every older lane test still describes it. The panel rebuilds the offsets only when the rows, the heights or the zoom
change; `rowOffsetBuilds()` counts the rebuilds and an E2E checks an idle frame makes none.

The fixed lanes (shots, overlays) keep their own height.

Clip labels follow a ladder (`ui::clipLabelFor`): the name and its speed ("Walk  1.5x") when it fits, the name, a
shortened name ending in an ellipsis (two characters at least), or nothing. The label is measured against its block,
which ends where the next clip starts, so it never runs over a neighbour.

## Consequences

- Normal is taller than the old single height (32 against 26), so a default panel shows a few fewer rows than before.
  Compact is the old density's replacement for big casts.
- A panel too short for its lanes compresses the rows with the lanes, from a scaled copy of the offsets made only
  while it is that short.
