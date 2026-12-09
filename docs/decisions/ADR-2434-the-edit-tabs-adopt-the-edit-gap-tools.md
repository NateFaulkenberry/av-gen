# ADR-2434: The Edit tabs adopt the edit-gap tools

- Status: Accepted (2026-12-09), eng/113-edit-gaps-adopt
- Uses: ADR-2429 (`modulation.set_route`), ADR-2431 (undoable stem and audio imports), ADR-2432 (`audio.get_feeds`,
  `sequencer.get_state {keys}`).
- Amends: ADR-2427 (the Audio tab's wrapped writes), ADR-2428 (the Timeline's reads), ADR-2433 (a route's chain was
  read-only).
- Code: `src/ui/edit/{modulation_logic,modulation_session,audio_logic,timeline_logic,document_edit}.*`,
  `src/ui/workspace/{modulation_tab,edit_audio_tab,edit_timeline_tab}.*`.
- Tests: `tests/unit/test_ui_modulation.cpp`, `test_ui_audio_timeline_logic.cpp`, `test_ui_audio_timeline_session.cpp`.

## Context

The three Edit tabs were built before the engine tools they wanted existed, and each carried a workaround: the Modulation
tab showed a route's chain read-only, the Audio tab read the whole project document for two numbers and wrapped the stem
tools in an explicit transaction that accepted a partial rollback (`irreversible: accept`), and the Timeline read key
times, values and interpolation out of the document.

## Decision

- **Modulation: a route is edited in place.** A row's Edit (routes the owner does not remake, and only when
  `modulation.set_route`'s gate is open) loads the route into the form as a draft. Apply sends `modulation.set_route` with
  the index and only the fields that differ from the route as it was (`setRouteArgs`): `source`, `op`, `polarity`,
  `component`, and `chain` whole when it differs (the tool replaces it whole; `{}` is the default chain). The target and the
  depth are never sent; the depth keeps its gesture. One call is one history entry. The engine binds the edit before
  keeping it, so a source that does not resolve or a chain the target refuses comes back as the row's refusal line and
  the route is untouched. The form lets go when the route moved or went away under it. Copy stays.
- **Audio: `audio.get_feeds`, and the undoable stem tools.** The feeds, the tempo override and the beat anchor come from
  `audio.get_feeds` (a Safe read, so the controls are known in a show too, though writes are still gated). Stem import,
  stem removal and the main-track import are plain `single` calls: undoable tools, one entry each. `DocumentEditor::wrapped`
  and every `irreversible: accept` are gone; `patch` is the one gesture left. Two behaviours follow from the engine:
  **removing a stem asks nothing** (Cmd+Z brings it back), and **an audio import whose file name is taken in the
  project's assets is copied as `name-2`** instead of overwriting the earlier file (the tab says nothing about it; the
  note names the file the person picked and the key the stem took).
- **Timeline: keys from `sequencer.get_state {keys: true}`.** The tracks (target, component, time base, enabled,
  `ownedBySequence`, `keyTimes`, and `keyDetails`: `[{time, value, interp}]`, added here, in the project file's vocabulary) come from it; the shots and markers still come from `document.get {project}`, because a
  patch needs their document index. The Keys table keeps its Value and Leaves-by columns, read from `keyDetails`. Move and delete are unchanged.
- **History labels are catalogue titles.** An implicit transaction (a mutating tool called outside a transaction) is
  named for the tool's human title ("Import an analysis stem"), not its dotted name, for every tool
  (`api::Session::call`). A test walks the catalogue: every title is non-empty, has no dot and differs from the name.

## Not done

Readable key names (`readableLabel`), which wait for the E-3 Inspector. Editing a route's target or component in the form.
