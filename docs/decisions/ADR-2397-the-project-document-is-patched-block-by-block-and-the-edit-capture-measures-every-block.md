# ADR-2397: The project document is patched block by block, inside the rollback domain; the edit capture measures every block

- Status: Accepted (2026-12-07), eng/e1-project-patch (engine items E1 and U-14; 113 `05-ui-readiness` row E1, `01-api-coverage` G1;
  Studio UI plan `25-plan-e-f-g` sections E.7 and F.5). Plan: `113-engine-architecture/10-e1-u14/PLAN.md`.
- Supersedes: nothing. Builds on ADR-2157 (`document.patch` on the scene), ADR-2153 (transactions), ADR-2164 (the load's
  preflight), ADR-752 (the edit capture), ADR-924 (`setSourcesDocument`), ADR-2320 and ADR-2391 (the show and the assistant).
- Code: `app/engine_project.cpp` (the block table: `patchableProjectBlocks`, `projectBlock`, `checkProjectBlock`,
  `applyProjectBlocks`; the lifted readers and writers `readLiveBlock`, `liveBlockJson`, `transportBlockJson`,
  `applyTransportBlock`, `audioAssetsJson`, `stemsJson`, `shotSpansJson`), `api/document_tools.cpp` (`patchProject`),
  `api/session.cpp` (the show refusal), `ai/transaction.cpp` (`projectBlocks` in the snapshot), `app/edit_capture.*` and
  `ui/edit_history.*` (`ProjectBlocksChange`).
- Tests: `tests/unit/test_project_patch.cpp` (the CPU suite).

## Context

`document.patch` accepted only `document: "scene"`. Everything a person edits in the project that is not the scene --
stem gain, offset and role; audio clips; feeds; the source rack; the tempo override and beat anchor; render and path-trace
settings; camera shot spans; the `live` block -- had no API write, so Studio's Edit workspace showed those rows read-only
and an agent could not set render quality. Two further facts made a plain "accept a project document" wrong: the
transaction snapshot (ADR-094) captured parameters, routes, presets, the timeline, the composition and the sequence and
nothing else, so a rollback would silently leave a stem or a source behind; and `EditCapture` (ADR-752) measured the same
list, so a Session edit to stems, feeds or `live` was not undoable and Optimize through the Session would have left no entry.

## Decision

1. **One table of blocks.** `Engine::patchableProjectBlocks()` is `live`, `feeds`, `assets.stems`, `assets.audio` (the
   `assets.audio` reference or the `assets.audioClips` list, never both), `transport` (loop, tempo override, beat anchor),
   `render`, `pathtrace`, `cameraShotSpans`, `effects`, `sources` (the source rack) and `sequence`. Each block has one
   writer (`projectBlock`: the function `projectDocument` calls), one document-only check (`checkProjectBlock`) and one
   installer (`applyProjectBlock`: the function `loadProject` calls). `loadProject`, a save, a patch, a rollback and an
   undo cannot disagree about what a block is. Absent is `null`, and is the default, as in a load.
2. **The patch.** `document.patch {document: "project", patch, dryRun?}` takes an RFC 6902 patch against the document
   `document.get {project}` returns, with every block written by `projectBlock` and a block the project does not have yet
   present and empty (so `/feeds/beat` can be added). The blocks whose JSON changed are checked by the load's readers
   **strictly**: a value the load only warns about (`live.profile: "bogus"`, a role that is not a role, a file that is not
   there, a tempo that is a measurement) is refused here. A patch that moves any other key is refused with the tool that owns
   it (`parameters`, `routes`, `timeline`, the scene, the environment, `format`). A new schema error is refused as in the scene
   patch. Nothing is applied until every block passes; then `applyProjectBlocks` installs them in load order (sequence last)
   and **puts every touched block back if one fails**. The result's `blocks` lists `{key, changed}`.
3. **The rollback domain grows to the table.** `SnapshotStore::captureDocument` gains `projectBlocks` (every block not
   already a document of its own: live, feeds, stems, audio, transport, render, pathtrace, shot spans, **the source rack**);
   `applyDocument` re-installs only the blocks that differ, through `applyProjectBlocks`, then re-applies the snapshot's
   parameters (a source the rack gained back registers its parameters at defaults). The source rack was outside the domain
   for the reason transaction.hpp gave -- restoring it meant re-attaching it to the bus -- and `setSourcesDocument` (ADR-924)
   already does exactly that. Files stay outside: a rollback restores the list of stems and clips, never the bytes.
4. **Live safety.** `document.patch` with `document: "project"` is refused while a show runs, for **every client, Studio's own
   session and the assistant included**, dry run included (`BUSY`, `details {field: "policy", retryAfterMs}`). Those sessions
   are exempt from the class rule until E5; this call has no exemption to lose, because it rewrites audio, the rack and the
   sequence under the audience. Nothing is deferred or queued. E5's operator approval can relax it in one place.
5. **U-14.** `ui::ProjectBlocksChange` (`before`/`after`, only the blocks that moved) is a record of `EditCommand`;
   `EditCapture` reads `capturedProjectBlocks()` (live, feeds, stems, audio, transport, render, pathtrace, cameraShotSpans)
   at `begin` and compares at `finish`; `applyEdit` installs them through `applyProjectBlocks`. The other three blocks keep the
   records they had (`TimelineChange`, `EffectChange`, `AutomationChange`), and `recordMeasuring(block)` names the record, so
   a test over the whole table fails when a block is added without one. Optimize's `performance.set_live_quality {applyLevers}`
   writes `live`, so through the Session it is one undo entry (unblocks F-9).

## Consequences

- API contract: `document.patch` input `document` gains `project`; output gains `blocks`; the catalogue, `docs/api/tools.md`
  and the schemas are regenerated (`tools/gen_api.sh`). No tool is added, so Studio's tool-id file does not move. The tool
  no longer declares the `composition` requirement (a project without a scene has blocks); the scene patch checks it itself.
- `docs/api/transactions.md`: the `document.patch` row says what a rollback restores for the project.
- Deferred (the same table, one row each): `shaders`, `states`, `worldMacros`, `palette`, `director`, the 2D `composition`
  layers, `presets`, and the scene-owned overrides (`heroes`, `lights`, `cameraDirection`, `staging`, `sceneNodes`).
  `assets.audio` with a plain reference swaps the file through the same mixer `loadAudio` uses; `assets.scene` and
  `assets.environment` stay with `project.open` and `environment.set`.
- An unsaved project resolves file references against the process's folder, as `projectBlockDir` says; a saved one against its own.
- Cost: `captureDocument` and `EditCapture::begin` now also write the block JSON (stems and clips ride the project's size+mtime
  hash cache).

## Amendment (ADR-2414): a failed audio load keeps the arrangement

`Engine::loadAudio` replaced the arrangement before decoding, and a file that did not decode left its clip in it. Since this
ADR put the arrangement in the snapshot (`projectBlocks.audio`), the project then named the refused file, and the file check
of a rollback ("a file the project names, as restored, is never deleted") kept the copy `asset.import_audio` made. A failed
load now puts the previous arrangement back, so the document names nothing it could not decode.
