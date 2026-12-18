# ADR-2900: Timeline track groups, by hand, in their own project block

Status: accepted

## Context

A project with hundreds of actors gives the Sequence panel hundreds of flat lanes. The owner asked for manual,
nestable groups (create, rename, reorder, collapse, drag tracks in and out, group the selection, delete a group without
its tracks), with undo and serialization. Scene-driven grouping was removed from v1 (docs/development/timeline-hierarchy/PLAN.md).

## Decision

- The organisation is a versioned top-level project block, `timelineGroups`
  (`{"version": 1, "root": [members], "groups": {id: {name, color?, children: [members]}}}`), modelled by
  `seq::TimelineGroups` (src/seq/timeline_groups.{hpp,cpp}). It is presentation only: the sequence, the bake and
  playback never read it, and the sequence's actors are never reordered by it.
- A member is a typed reference, a one-key object `{"<kind>": "<id>"}`. This build knows `group` and `actor`; any other
  kind is kept in place and written back, so other track kinds (parameter tracks, lights) can join groups later with no
  format change. Vegetation or a key light is grouped today only when it is driven by a sequence actor.
- Rules (`validate`): every group listed exactly once and reachable from the root; a member appears at most once; names
  are non-empty. An unlisted actor follows the listed members at the top level in sequence order; a listed actor that no
  longer exists is kept and not drawn, so an undone deletion finds its group again. A block this build cannot read
  (a newer version) is a load warning, the tracks show ungrouped, and the block is saved back unchanged.
- Every edit is pure (`createGroup`, `renameGroup`, `deleteGroup`, `moveMembers`, ...) and is written as the whole block
  with `document.patch {document: project}` through the person's Session: one history entry, undone by restoring the
  block (a `ProjectBlocksChange`), with no re-bake. `timelineGroups` is a patchable and captured project block.
- Which groups are folded is view state, `editor.timeline.collapsed`, saved with the project and never an edit.

## Consequences

Grouping cannot change what plays. Group ids are 8 hex digits minted by the panel; actor ids are the references, so a
renamed actor id (not offered in the UI) would fall out of its group. `tests/unit/test_timeline_groups.cpp`,
`tests/unit/test_timeline_rows.cpp`, `tests/integration/test_timeline_groups_project.cpp` and the `timeline` Studio E2E
category cover it.
