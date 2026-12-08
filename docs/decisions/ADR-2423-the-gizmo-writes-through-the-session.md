# ADR-2423: The viewport gizmo writes through the Session: one transaction per drag, one write path for Edit and Advanced

- Status: Accepted
- Date: 2026-12-08
- Programme: Studio UI overhaul (114), Phase E (piece E-4); builds on ADR-2406 (`GestureTransaction`), ADR-2410 (the Edit
  frame, which left the gizmo on the legacy path), ADR-2411 (the live policy in the catalogue) and ADR-2412

## Decision

1. **A gizmo drag is one `GestureTransaction`.** The press opens "Move <name>" / "Rotate <name>" / "Scale <name>" (or "<n>
   objects"); each frame of the drag sends the latest value per target, once, at the client's next frame; the release is
   one commit and so one history entry, authored by the operator session ("You" in the History tab). The pieces are
   `ui::edit::GizmoSession` (ImGui-free, `ui/edit/gizmo_session.hpp`) and `WorldEditor::attachGizmoSession`.
2. **What a drag writes.** A node: `scene.set_node_transform {name, position[, rotation][, scale]}` (a Move writes
   position, a Rotate rotation and position, a Scale scale and position, all in the node's own frame, as before). A light:
   `parameter.set` on `lights/<id>/position` (and `azimuth`, `elevation` for an aimed light turned). A camera rig:
   `parameter.set` on its `position` and `target`. Several selected objects are several targets of the same transaction:
   still one entry.
3. **The legacy path is gone, for both workspaces.** The world editor's gizmo no longer calls `setNodePosition`,
   `setNodeRotation`, `setNodeScale` or `setBase` on a parameter, and no longer opens an `EditHistory` drag
   (`beginDrag`/`commitDrag`/`cancelDrag` are not called by the gizmo). Advanced's gizmo is the same `WorldEditor`, so it
   moved with it: one write path. An editor with no Session (a headless run has no operator session) offers no gizmo. The
   panel's own offset and transform fields, the arrow-key nudge, placement, paint and group stay on their legacy code in
   Advanced; they are not the gizmo and this piece does not move them.
4. **Esc** sends the values from the press back through the same transaction and commits, which holds no change, and the
   history sink drops an empty command: nothing is recorded and no whole-document rollback is paid (plan RE3). The same
   path is used when a camera modifier takes the pointer, the workspace turns read-only, or a value of the drag is refused.
   A project change mid-drag lets go without writing into the new project.
5. **A refusal is at the press, and visible.** The press asks the availability cache for `transaction.begin`,
   `scene.set_node_transform` and `parameter.set` together (the worst gate wins, as the property row does). Refused (a
   show, the engine's live tier, a Busy answer), no drag starts: the gizmo does not move, so nothing can snap back, and the
   standard one-line notice ("Move a was not changed: Not during a show (Waits for the show to stop)") is drawn over the
   canvas for four seconds. The live tier is the one the availability cache already reports; the gizmo adds no table of its
   own, so ADR-2418's catalogue-derived tiers change nothing here. A drag whose values are refused midway (the show began,
   an agent took the writer) is cancelled the same way and says why.
6. **One frame of latency, accepted.** The Session sends a drag's value at the client's next frame, so the picture follows
   the pointer one frame behind where the legacy path wrote at once. The gizmo's frame is re-read every frame, so it
   follows the object, and the drag still re-derives every value from the press (no accumulated rounding).
7. **Checks.** CPU: `test_world_editor.cpp` drives a real operator session through the editor: one entry, labelled, authored
   "You", undo and redo restore exact values; Esc restores and records nothing and the dead drag does not revive; a press
   gated Busy starts no drag and sets the notice; a Scale drag writes scale and position in one entry. The old rotate
   test runs through the Session. `--ui-script gizmo` now fails the run unless every drag is exactly one `Move` entry
   whose transform moved, and an undo three frames later puts the transform and the history back exactly (the arm cannot
   push a key, so Esc is covered by the CPU test).

## Not done here

The panel's offset and transform fields and the arrow-key nudge still use `EditHistory` drags directly. Moving them is the
inspector's work (E-3) and Advanced's retirement.
