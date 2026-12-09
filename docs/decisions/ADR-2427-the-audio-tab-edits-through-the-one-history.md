# ADR-2427: The Audio tab: stems, meters, feeds and tempo are edited through the one history

- Status: Accepted
- Date: 2026-12-08
- Programme: Studio UI overhaul (114), Phase E (piece E-7); builds on ADR-2410 (the Edit frame), ADR-2406 (the kit and
  `GestureTransaction`), ADR-2397 (`document.patch` on the project, and the edit capture's U-14), ADR-2411 (the per-tool
  live policy)

## Context

The plan gave E-7 a read-only form (gain, offset, role, feeds, tempo and anchor visible, "Edit in Advanced"; stem
import and removal labelled "not undoable yet") because the engine could not write those blocks undoably. ADR-2397 landed
that: `document.patch {document: "project"}` writes `assets.stems`, `feeds` and `transport` block by block, the edit
capture measures every one of them, and a rollback restores them. So E-7 is the editable tab.

## Decision

1. **The Audio tab is the Edit workspace's third bottom tab.** It shows the main track (file, length, beats, tempo) with
   "Import main track...", the meters, the stems table, the feeds and the tempo. Its code is its own files
   (`ui/workspace/edit_audio_tab.*`, the logic in `ui/edit/audio_logic.*`); the frame only constructs it and calls `draw`.
2. **Reads.** Stems from `audio.list_stems`, the main track from `sequence.get_state` (`audio`), the meters from
   `audio.get_analysis` at 10 Hz (the property row's `PollGate`; one call in flight; nothing polled while the tab is not
   drawn), all revision-keyed through the shared read cache except the meters. The feeds and the tempo override and its
   anchor have no lighter read than `document.get {project}`, so the tab reads that, deferred, revision-keyed, and only
   while its tool is available (it is `never` in a show: the last answer stays and the controls are disabled).
3. **Writes are ONE history entry each** (`DocumentEditor`, `ui/edit/document_edit.*`):
   - a stem's gain, offset, role and label, a feed, the tempo override and the beat anchor are one `document.patch`
     inside a `GestureTransaction` (press opens, release commits). The patch opens with a `test` of the stem's key at its
     index, so an edit made from a stale read is refused whole instead of landing on another stem;
   - a stem import, a stem removal and the main-track import are session-class tools, which the session's implicit
     transaction does not record, and which are not `undoable` to the session's own rollback (inside an explicit
     transaction they are refused unless the caller passes `irreversible: accept`). `DocumentEditor::wrapped` opens the
     gesture's transaction, makes the call with `irreversible: accept` and commits: the session's rollback point is
     then partial, but the edit capture measures `assets.stems` and `assets.audio` (U-14), so the commit is still ONE
     history entry and `Undo` takes the stem (or the track) back and `Redo` returns it. A test pins this for the import,
     the removal and the main track. Files stay in the project.
4. **A drag commits once, on release.** `FieldEdit` holds the dragged value, commits when the drag ends on a different
   value, cancels on Esc, and keeps showing the committed value until the (debounced) read agrees or 1.5 s pass, so a
   field never snaps back to the old number. A refusal leaves the value as it was and says why in one line (the row's
   `refusalNotice`).
5. **The live policy is read, not copied.** Every control asks `availability.gate(tool)` (for the patch and the wrapped
   tools, `transaction.begin` combined with the writer). In a show, `document.patch`, `audio.import_stem`,
   `audio.remove_stem`, `asset.import_audio` and `document.get` are `never`; the control is disabled and its tooltip is
   the catalogue's `liveShowWhy`. No refusal table is kept here.
6. **File dialogs are Studio's.** `EditHost::pickAudioFile` opens the native audio dialog; the answer arrives on a later
   frame and starts the import. A stem's key is made from the file name (`stemKeyFromFile`: lower case, `[a-z0-9_]+`,
   unique).

## Not done here (engine or scope)

- A per-stem level meter: the signals exist (`stem.<key>.level`) but the tab polls only `audio.get_analysis`; one
  `signal.list` poll per visible stem is the next step.
- `audio.import_stem` and the analysis it runs on the host thread run inline inside the gesture; a long stem stalls the
  frame for its `analysisMs`. A deferred route for a session tool inside a transaction is an engine question.
- A stem gain or offset edit goes through `setStems`, which the patch installs as a block; whether that re-analyses
  every stem or only the changed one is the engine's, and is measured in the gate notes rather than assumed.
- Audio clips (the arrangement) stay in Advanced.

## Consequences

- Tests: `tests/unit/test_ui_audio_timeline_logic.cpp`, `tests/unit/test_ui_audio_timeline_session.cpp` (`[adr2427]`).
- No engine change, no shim: the tab reads the catalogue's gates and the generated tool ids.
