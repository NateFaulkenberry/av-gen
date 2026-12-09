# ADR-2428: Timeline-lite: markers, shots and keys are listed, added, edited and removed through the one history

- Status: Accepted
- Date: 2026-12-08
- Programme: Studio UI overhaul (114), Phase E (piece E-8); builds on ADR-2410 (the Edit frame), ADR-2427
  (`DocumentEditor`, `FieldEdit`), ADR-2397 (`document.patch` on the project), ADR-2408 (`sequencer.move_key`,
  `sequencer.delete_key`), ADR-2411 (the per-tool live policy)

## Context

The plan gave E-8 a read-only form for moving and deleting a key and for editing a shot, because the engine had no single-key
edit and could not patch the `sequence` block. ADR-2408 and ADR-2397 landed both, so E-8 is editable.

## Decision

1. **The Timeline tab is the Edit workspace's first bottom tab**, in its own files (`ui/workspace/edit_timeline_tab.*`,
   logic in `ui/edit/timeline_logic.*`). It has an "add at the playhead" row (marker with a Section or Cue kind, shot with
   a length, a key on a parameter path that defaults to the inspector's first row), a ruler (shots as blocks, markers as
   lines, keys as dots, the playhead; a click or drag seeks), and a Shots, Markers and Keys list.
2. **The list comes from the project document** (`document.get {project}`: `sequence` for shots and markers, `timeline`
   for tracks and keys). It is the one read that names each item by the index a patch needs, and a key's exact time. It is
   `never` in a show, so during one the last answer stays and every edit is disabled. `sequencer.get_state` adds which
   tracks the installed sequence owns (`ownedBySequence`); those tracks are read-only here, because the sequence replaces
   their keys when it is installed again (ADR-2408).
3. **One call or one gesture per edit, one history entry** (ADR-2427's `DocumentEditor`):
   - add a marker, a shot, a key: `sequence.add_marker`, `sequence.add_shot`, `sequencer.add_keyframe` at the playhead;
   - move a key (a time field, commit on release) and delete a key: `sequencer.move_key`, `sequencer.delete_key`, a key
     named by its track (target and component) and its time in the track's own time base;
   - edit a shot's name, start or length, remove a shot, remove a marker: `document.patch` on `/sequence/...` inside a
     `GestureTransaction`, each patch opening with a `test` of the name at that index so a stale read is refused whole.
   - seek: "Go to" and the ruler use the frame's one coalesced seek (`sequencer.set_playhead`).
4. **Refusals are said before they are sent, and again when the engine says them.** A move onto another key, a negative
   time, the only key of a track, a shot with no length, and a shot with no name each have a one-line reason from
   `timeline_logic`; the engine's own refusal (ADR-2408: `CONFLICT`, `NOT_FOUND`) reads as the same one line and records
   nothing.
5. **The live policy is the catalogue's.** Each control uses `availability.gate(tool)` (the patch tools combined with
   `transaction.begin`); `sequencer.move_key`, `sequencer.delete_key` and `sequencer.set_playhead` are `never`, the adds are
   `paused`. Disabled controls carry `liveShowWhy`. No table of refusals is kept here.

6. **Captures.** `--capture-ui-open edit-tab:<tab>` shows a bottom tab with no demo drags first (a project with no nodes cannot
   run the drag demo), and `edit-timeline:<shots|markers|keys>` brings one of the Timeline's lists forward.

## Not done here

- Dragging a key or a shot on the ruler (the ruler seeks only); tangents and interpolation edits; overlays and actors; a
  shot's scene and camera. The ruler's time field is the edit surface.
- Removing a whole track (`sequencer.remove_track` exists; the tab does not offer it yet).
- Marker rename and move: the engine has no marker edit and a patch of a marker is possible, but it is not asked for by the plan.

## Consequences

- Tests: `tests/unit/test_ui_audio_timeline_logic.cpp`, `tests/unit/test_ui_audio_timeline_session.cpp` (`[adr2428]`).
- No engine change, no shim.
