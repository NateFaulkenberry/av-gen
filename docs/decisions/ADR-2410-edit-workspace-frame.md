# ADR-2410: The Edit workspace's frame: dock tree, outline, viewport and gizmo, inspector host, transport strip, History and Problems

- Status: Accepted
- Date: 2026-12-07
- Programme: Studio UI overhaul (114), Phase E (piece E-2); builds on ADR-2406 (the kit), ADR-2365 (Inspect), ADR-2269 (the registry)

## Decision

1. **One dock tree, `ws/edit`.** Left, the outline; centre, the viewport with the transport strip under it; right, the
   inspector; across the bottom, five tabs (Timeline, Modulation, Audio, History, Problems). No writer banner, by the
   owner's rule. The layout is rebuilt only by "Restore default layout" or a layout-version bump.
2. **The outline is Inspect's.** `InspectWorkspace` draws it and its model keeps reading while Edit is the workspace, so
   the two workspaces share the one outline, the one selection and the one revision-keyed read cache. Choosing "Audio
   stems" in the outline opens Edit's Audio tab.
3. **The viewport is the Primary canvas.** It is the same canvas, picking and toolbar as Inspect's, in a window of its own,
   with the world editor writable (the gizmo and the viewport pick). Like Inspect's, looking around never moves the film's
   camera: a drag while the film shows switches to the editor viewpoint first. (The gizmo still writes through the legacy
   edit path; E-4 moves it onto a `GestureTransaction`.)
4. **The inspector host.** Until the sections arrive (E-3) it shows the selection's own parameters as property rows, from
   `parameter.search` (a node's `nodes/<name>/` values, a light by name, the camera or environment group). The frame holds
   the ONE `RowReader` and ONE `RowGesture` every row shares: the reader is told the paths drawn this frame (none drawn,
   none read), is fed the routes from the revision-keyed `modulation.list`, and is cleared when another project opens. The
   row menu acts: copy path, MIDI Learn, Show in Modulation (opens that tab) and Add key (`sequencer.add_keyframe` at the
   playhead, gated by that tool).
5. **The transport strip.** Play, pause, stop, loop, rate and volume are Studio's own transport (safe in a show). A scrub
   and a one-frame step are `sequencer.set_playhead`, so a seek during a show is refused where it always was, and the strip
   says why. One seek is in flight at a time and the newest position wins (`SeekCoalescer`): dragging does not queue a call
   per frame behind a slow re-simulation. Step is a seek by one frame, not `transport.step`, which needs the stepped policy.
6. **History tab.** The one undo history as a list, future above the present and past below, with author, a "now" marker
   and a "saved" marker; hover shows what the transaction changed; a click is `EditSystem::jumpTo`, refused with the reason
   while a task holds the writer. The assistant's sink is named "Claude" as its author.
7. **Problems tab.** "Check project" is `project.validate` (gated: Busy in a show), the opened project's warnings come from
   `project.get_state`, and rows carry "Go to" from the pointer table: a node or light selects it, the environment or camera
   selects that, a parameter opens its row at the top of the inspector, a bottom-tab target opens that tab; what Edit cannot
   edit yet says so and points to Advanced. The last `document.patch` findings have a method (`notePatchFindings`) but no
   event source on the Studio side yet, so they are not shown.
8. **Timeline, Modulation and Audio tabs** say plainly that the work is in Advanced for now, with an "Open Advanced"
   button; they arrive with E-6, E-7 and E-8.
9. **Checks.** `--ui-script gesture` drags three parameters through the frame's own gesture and fails the run unless every
   drag leaves exactly one history entry. `--capture-ui-open edit-demo:<tab>` does two real drags, then shows the tab, for
   the look capture (`--workspace edit`).

## Not done here

The inspector's sections (E-3), parameter-search views, the Draft switch (D2), the gizmo through the Session (E-4) and the
three read-only tabs (E-6 to E-8).
