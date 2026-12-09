# ADR-2431: Stem and audio imports and removals are undoable edits

- Status: Accepted (2026-12-08), eng/113-edit-gaps
- Used by: Studio's **E-7 Audio** tab (`ui/114-e7e8`, ADR-2427): `DocumentEditor::wrapped` no longer needs to open a
  transaction and pass `irreversible: accept` for `audio.import_stem`, `audio.remove_stem` and `asset.import_audio`.
- Code: `src/ai/engine_tools.cpp` (`projectAudio`, the three tools).
- Tests: `tests/unit/test_api_edit_gaps.cpp` (`[adr2431]`), `tests/unit/test_api_stems.cpp`.

## Context

The three tools were session writes: `mutatesSession`, `undoable: false`. A Session therefore ran them with no implicit
transaction (nothing recorded them in Studio's edit history) and refused them inside an explicit transaction unless the
caller passed `irreversible: accept`, which marked the transaction partial. The reason (ADR-2158) was that the stem list
was session state no snapshot reached. ADR-2397 changed that: `assets.stems` and `assets.audio` are blocks of the
snapshot's `projectBlocks` and of the edit capture, installed by `applyProjectBlocks`. The remaining objections were the
files and the bus.

## Decision

1. **The three are `mutatesProject`, `undoable`, `rebind` class**, still `never` in a show ("it changes what the audience is
   hearing"). The Session now opens the implicit transaction for them, so one call is one entry of the edit history, an
   explicit transaction takes them without `irreversible` (and is not partial), and a rollback restores the stem list or the
   audio arrangement through the snapshot.
2. **The copied file is not state.** An undo through the edit history puts the project entry back and **leaves the file in
   the project's assets**; the redo finds it (the history cannot re-copy a file it does not hold). A rolled-back
   *transaction* still deletes a copy it made when nothing names it once the document is restored, by the compensation log
   (ADR-2153): that is a different promise (the transaction never happened) and is unchanged. An orphan stem or track in an
   asset folder is inert, and importing the same bytes again reuses it (ADR-2156's identity rule).
3. **An import never overwrites.** `audio.import_stem` already did not. `asset.import_audio` wrote `audio/<name>` over an
   existing file of that name, which an undo could not put back. It now follows the stem rule: the same bytes already there
   are the track (`duplicate: true`, nothing copied, a use recorded so a rollback keeps it), different bytes go beside it as
   `<name>-<n>.<ext>`. This is the one behaviour change; the old file is not lost when the track changes.
4. **The bus is not state.** The stem signals an import declares stay declared after an undo and read inactive, as they
   already did after `audio.remove_stem` and after a rollback. A route on one binds to a silent signal until the stem is
   back. This was the reason the doc kept `undoable: false`; it is the same inert residue the removal always left, and a
   re-import redeclares the same names.
5. **Cost and thread are unchanged.** The analysis still runs on the host thread inside the call; a long stem stalls the
   frame for `analysisMs` (reported). The implicit transaction adds one snapshot capture (the stems block rides the size+mtime
   hash cache).

## Consequences

- `docs/api/transactions.md`: three rows now say what a rollback and an undo restore. The catalogue and `tool_ids.gen.hpp`
  change (`mutatesProject`, `undoable`, class `rebind`).
- Studio can drop its `irreversible: accept` wrapper for these calls on adopting this; the `partial` transaction it produced
  disappears.
- Not done: undo does not delete the orphan file (it is inert, and a delete would break the redo); a "clean unused assets"
  sweep is a separate tool.
