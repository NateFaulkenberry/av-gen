# ADR-2406: Phase E's first pieces: live-show tiers, the property row, parameter search, history authorship, Problems logic

- Status: Accepted
- Date: 2026-12-07
- Programme: Studio UI overhaul (114), Phase E (pieces E-12, E-1, E-5, E-9, E-10); builds on ADR-2264, ADR-2265, ADR-2366

## Decision

1. **Live tiers (E-12).** `ui/session/live_overlay.*` stays the one table, now with three tiers: Safe, Paused and Never.
   Reads, play and pause, closing an open gesture and `job.cancel` are Safe. An instant or rebind edit of the project
   (`parameter.set` and `reset`, `environment.set`, `camera.set`, a node's transform and visibility, modulation depth, the
   additive rebinds) and `transaction.begin` are Paused: each gesture snapshots the whole document, so every Edit gesture is
   refused during any show until the engine's values-only transaction (E40) measures under 2 ms. Structure, jobs, project
   calls, seeks, imports, `audio.remove_stem`, `performance.set_live_quality` and the reads that serialise the whole document
   (`document.get`, `project.diff_saved`, `project.create_snapshot`) are Never. Paused and Never read Busy with
   "Waits for the show to stop"; a refused call is never queued. `kLiveRefusedByName` becomes `kLiveTierByName` with no
   alias. A sweep test walks every tool: a tool that changes something and lands Safe must be named in the test.
2. **The property row (E-1).** `ui/kit/property_row_logic.*` decides what a row shows (base, modulated, key dot, route
   badge, reset, the overridden warning, the menu with MIDI Learn); `ui/kit/row_session.*` holds the 10 Hz `parameter.get`
   reader and `RowGesture`, one drag bound to one `GestureTransaction`: Esc sets the before value and commits nothing (the
   sink drops an empty command), a refused press snaps the value back and sets a one-line notice; `ui/kit/property_row.*`
   draws it. Read-only without a gesture (Inspect).
3. **Parameter search (E-5).** `ui/edit/param_search.*`: debounced 150 ms, `Refetch::OnScene` through the revision-keyed
   cache, paged on request, parsed when the answer changes.
4. **History authorship (E-9).** `EditCommand` gains `author` (empty is the person) and `affected` (the Session's
   `transaction.commit` block, compacted). `TransactionSink::noteAffected` hands it to the history sink after the commit;
   `EditHistory::setAuthor`, `setAffected`, `undoEntries` and `redoEntries` expose it, `EditSystem::savedState` finds the
   saved marker, and `ui/edit/history_model.*` builds the list (future, present, past, start). `relabel` is unchanged.
5. **Problems logic (E-10).** `ui/edit/pointer_editor.*` is the pointer-to-editor table (token patterns, most literal
   tokens wins); `ui/edit/problems_model.*` merges Validate, the open warnings and the last patch's findings, de-duplicated
   and ordered by severity, with Validate rows marked stale when the project has moved.

None of it is wired: the views, the Go to hookup and the application hookups wait for the Edit workspace and for the
Create stack's merge.
