# ADR-3050: Parameter tracks and modulation routes are timeline rows

Status: accepted

## Context

Until now the timeline's rows were sequence actors only (PLAN section 10, decision 2). The owner decided on 2026-12-18
that parameter animation tracks and modulation routes get rows of their own, and that they are grouped, folded, searched
and coloured like actors. Neon Dreams holds about 800 parameter tracks and 120 routes. The saved file may change only in
its timeline blocks.

## Decision

- **Keys.** A group member is `{"actor": id}`, `{"group": id}`, `{"param": key}` or `{"route": key}`. A parameter track's
  key is its target, with `#c` when the track keys one component (`clouds/glow/29/intensity#0`). A route's key is
  `source>target`, with `#c` for one component (`response.level>procedural/mLevelFill/transform/scale#1`). When two routes
  share a key, the later ones are numbered `~2`, `~3` in document order. Keys are computed from the parameter timeline
  and the routes (`seq::parameterKeys`, `seq::routeKeys`); nothing new is stored on a track or a route.
- **Which items.** Parameter tracks that a sequence bakes from its actors (`Engine::sequenceTargets()`) are not rows,
  because their actor is the row. Only authored routes are rows. Routes that a graph, an entity or a macro made are
  left out (`app::timelineItems`).
- **Sections.** Parameter tracks and routes in no group sit after the top-level groups and actors, in two rows named
  "Parameters" and "Routes" (`@params`, `@routes`). Each is folded until opened. A click anywhere on a section opens or
  folds it. Its open state is saved per project in `editor.timeline.open`. A section is not a group: it has no colour
  or lock, no drop into it, and nothing can be dragged out of it except into a group. A folded section draws the
  overview lane of what it holds (ADR-2970).
- **Rows.** A parameter row is as tall as a group header. It shows a short label (the target without `nodes/`, with a
  component as `.x`), the moving segments, and the keys in view. A route row shows "source -> target", a bar across the
  piece while the route is on, and its amount. The visibility dot and the actor selection stay with actors only.
- **Behaviour.** Everything else is as for actors: drag into and between groups, the header menu (Move to group, Reveal
  containing group, group from selection), lock, inherited colour, Find (by key, node, target, label, source or group)
  and Collapse all, which folds the sections too. Expand all leaves the sections as they are, because opening 800
  rows is rarely what it is for.
- **The file.** Only `timelineGroups` and `editor.timeline` change. The parameter timeline, the routes and the sequence
  are untouched. Unit and integration tests check this, on the Neon Dreams copy as well.

## Consequences

- A key names what a track or route drives, not which object it is. If a route is retargeted, its row leaves the group,
  and the old key stays in the block as a stale member until it is pruned (ADR-2900). The `~n` numbering moves if an
  earlier route with the same key is removed.
- Budgets at 1,000 parameter tracks and 200 routes (`test_timeline_budget.cpp`, `[needs-lock]`): rows and offsets under
  1 ms, the search index under 5 ms, a Find keystroke under 2 ms, the folded lanes under 5 ms.
