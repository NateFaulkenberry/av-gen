# ADR-3052: The timeline tools take parameter tracks and routes

Status: accepted

## Context

Every phase ships its agent tools with it. Parameter tracks and routes need no new tool, only room in the existing ones.

## Decision

- `timeline.create_group`, `timeline.move` and a `timeline.organise` plan group take `params` and `routes` (keys, as
  ADR-3050) beside `tracks` and `groups`. Each call is one undo step, attributed to its role, and Paused in a live show
  like the other group edits.
- `timeline.find_tracks` searches parameter tracks and routes as well, and returns each match with its `kind` (`actor`,
  `param` or `route`) and its key. A `match` in an organise plan takes the members it finds, whatever their kind.
- `timeline.organise {auto: true}`, with nothing named, places every ungrouped actor, parameter track and route.
- `timeline.list_groups` reports `params`, `routes`, `ungroupedParams` and `ungroupedRoutes`. `timeline.group_activity`
  counts parameter tracks and routes.
- The edit sink's backstop also organises the parameter tracks and routes that a request added (ADR-3051).
- The orchestrator context, the engine role's prompt and the scene-authoring skill say this.

Role audit: no tool is added or moved. The orchestrator and the engine agent edit groups as before. The art agent keeps
only the read-only ones (`timeline.find_tracks`, `timeline.list_groups`, `timeline.group_activity`), which now show it
parameter tracks and routes as well.

## Consequences

- An agent that keys parameters or adds routes and does not group them still leaves them grouped, as a separate undo
  step.
