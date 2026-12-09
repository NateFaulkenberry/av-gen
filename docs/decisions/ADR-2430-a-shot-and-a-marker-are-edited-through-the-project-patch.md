# ADR-2430: A shot or a marker is edited and removed through `document.patch`, not through three more tools

- Status: Accepted (2026-12-08), eng/113-edit-gaps
- Used by: Studio's **E-8 Timeline** tab (`ui/114-e7e8`, ADR-2428), which already writes through it. No code change.
- Tests: `tests/unit/test_api_edit_gaps.cpp` (`[adr2430]`).

## Context

The Timeline tab edits a shot's name, start and length, removes a shot and removes a marker with `document.patch
{document: project}` on the `sequence` block (each patch opening with a `test` of the name at that index). The question was
whether `sequence.set_shot`, `sequence.remove_shot` and `sequence.remove_marker` are better, given ADR-2397.

## Decision

**`document.patch` on the `sequence` block is the intended route; no tool is added.**

- ADR-2397 made `sequence` one of the project's patchable blocks, with one writer (`projectBlock`), one strict reader
  (`checkProjectBlock`), all-or-nothing install, a place in the snapshot's `projectBlocks` and a record in the edit capture.
  An RFC 6902 patch against it is validated by the same reader a load uses, so **every field of a shot** (camera preset, scene
  slot, spans, overlays, actors, clips ...) is editable and checked, where a dedicated tool takes the handful of fields it
  was written for and must grow with `seq::Shot` forever. Three tools would be a second, narrower writer of the same block.
- Undo coverage is already complete and is measured, not claimed: a patch is one history entry, `rollback` restores the block
  (`test_project_patch.cpp`, and the `[adr2430]` cases here for a shot edit, a shot removal and a marker removal).
- The show policy is the same: a project patch is refused while a show runs for **every** client (BUSY), which is what the
  brief asked of the three tools.
- The stale-read hazard (an index that moved) is answered by the patch's own `test` operation, which refuses the whole
  patch; a tool taking a name would need its own not-found/ambiguity rules for a shot name that is not unique in a bad file.
- `sequence.add_marker`, `sequence.add_shot` and `sequence.add_overlay` stay: they are older (they re-install the
  sequence and report `unresolved` tracks), take few arguments, and the assistant reaches for them. The asymmetry (add is a
  tool, edit and remove are patches) is accepted, and written here so that nobody adds `set_`/`remove_` tools to "complete" it
  without a field a patch cannot express.

## Consequences

- The cost is that the caller reads the document to know a shot's index (`document.get {project}` is `never` in a show,
  which does not matter: the patch is refused too). The cheap read of the same facts is `sequence.get_state`.
- Revisit if a client needs to edit a shot **during** a show: that is a live-policy question (a `sequence.set_shot` that is
  `paused`), not a coverage one, and would need E40's values scope first.
