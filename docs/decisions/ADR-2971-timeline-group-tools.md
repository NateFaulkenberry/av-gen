# ADR-2971: Agents arrange the timeline's groups through `timeline.*` tools

Status: accepted

## Context

Phase 1 (ADR-2900) and Phase 2 (ADR-2970) gave the person groups, folding and overview lanes in the Sequence panel. An
agent could reach the same block only by writing `timelineGroups` whole with `document.patch`: it had to read the
block, compute the tree itself and write it back, and nothing stopped it from rearranging what the person had arranged.

## Decision

Eight Session tools in `src/api/timeline_tools.cpp`, registered for every client (`registerTimelineTools`):

| Tool | Class | Live show |
|---|---|---|
| `timeline.list_groups` | read | safe |
| `timeline.group_activity` | read | safe |
| `timeline.create_group` | project edit, undoable | paused (each edit snapshots the document for its undo entry) |
| `timeline.move` | project edit, undoable | paused |
| `timeline.rename_group` | project edit, undoable | paused |
| `timeline.delete_group` | project edit, undoable (its tracks stay) | paused |
| `timeline.fold` | session (view state, no undo entry) | safe |
| `timeline.organise` | project edit, undoable (ADR-2973) | paused |

- Each edit is the pure operation of `seq/timeline_groups.hpp` on the current block, then stamped and checked
  (ADR-2972) and installed with `Engine::applyProjectBlocks`, so it is exactly what the panel's menu does. A call
  outside a transaction is one undo entry named by the tool's title; the change is noted as
  `project/timelineGroups`, so the transaction's call log names the role that made it.
- A group is named by its id or by a name only one group has; a track is a sequence actor, by id.
- `timeline.list_groups` returns the groups in tree order with parent, depth, members, track count, `folded` and
  `arrangedBy`, the top level's members and the ungrouped tracks.
- `timeline.group_activity` builds the Phase 2 lanes on demand and returns spans of activity with the most tracks
  active at once in each. To make that reachable from the API library, `GroupActivity` moved from `src/ui/timeline/`
  to `src/seq/timeline_activity.*` (namespace `seq`); the panel uses it unchanged.
- The engine counts fold changes (`Engine::timelineCollapsedRevision`), and the panel keys its rows on it, so a
  `timeline.fold` call shows in the panel the next frame. The panel's own fold counter is gone.

Roles: the orchestrator and the engine agent get every `timeline.*` tool (they get every non-art tool). The art agent
gets the two read tools only, as it does for every domain: it imports assets and makes no sequence actors, so it has
nothing of its own to arrange. The role prompts and the scene-authoring skill tell agents to use these tools and never
patch `timelineGroups`.

For tests, the fake Claude reads an `onMessage` list beside `turns`: a message containing an entry's text plays that
entry's turns and leaves the shared cursor alone.

## Consequences

- Parameter tracks and routes are not rows of the strip, so they cannot be grouped yet; a group's members are sequence
  actors and groups. The member format (ADR-2900) already allows another kind later.
- `document.patch` of `timelineGroups` still works and goes through the same stamp and guard (ADR-2972).
