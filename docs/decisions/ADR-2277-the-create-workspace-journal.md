# ADR-2277: The Create workspace's journal, beside the project, copied from the engine

- Status: Accepted (2026-11-27), ui/114-create (Studio UI overhaul, Phase B, A2; plan sections 7.3 and 14 Q7, Q-N10)
- Code: `app/workspace_journal.{hpp,cpp}` (ImGui-free), written by `ui/workspace/create_logic.cpp` (`CreateModel`)
- Tests: `tests/unit/test_workspace_journal.cpp`, `tests/unit/test_create_logic.cpp` (`[ui][create]`)

## Context

The assistant's history lived only in memory: a restart lost every task, and nothing tied a task to the project it
changed. The plan puts iterations, notes, the review set and outcomes in a Studio journal beside the project, never in
the project document (Q7), and travelling with the project folder (Q-N10).

## Decision

- **Where:** `<project folder>/.avgen/studio/journal.jsonl`. The catalogue and `output.list` skip dot folders.
- **Format:** append only, one JSON object per line, `"v": 1`. The state is the fold of every record; a later record
  supersedes an earlier one with the same key (an iteration by `id`, an outcome by `iteration`).
- **Records in Phase B:** `iteration` (`id`, `n`, `request`, `at`) when Studio first sees a control-plane task, and
  `outcome` (`state`, `summary`, `error`, `rolledBack`, `toolCalls`, `modelTurns`, `transaction.changedTargets`,
  `usage`, `at`) when it reaches a terminal state.
- **Copied, never computed.** Every outcome value is copied from `ai::TaskOutcome`, whose change list and counts come
  from `transaction.commit`. Absent values are omitted, never written as zero. The journal adds only its own
  bookkeeping: type, id, iteration number and the time it wrote the record.
- **A tolerant reader.** A torn last line, a broken line, a newer version, an unknown type (delegations and the
  review set are Phase C) and an outcome for an unknown iteration are skipped and counted; the rail's foot says how
  many lines were not read. Unknown fields are kept and written back. An append after a torn line ends that line
  first.
- **Ids are per Studio run for now:** `s-<UTC start>-<pid>/<task id>`. Session-unique job ids and provenance come
  with API level 3.
- **Read-only projects** (`session.info.project.writable` false) and projects without a folder are not written; the
  rail says "Not recorded" and why.

## Consequences

- Reopening a project rebuilds its rail from the journal. A rebuilt iteration is not live: its steps and its undo
  belonged to the run that made it.
- Save As does not copy the journal (Q-N10). A Clear command is a later item.

## Revisit triggers

- ~~API level 3 and the control-plane change U-8~~ (done, 2026-12-06, ADR-2281 amendment): the outcome copies the
  transaction's whole `affected` block, job ids included, and the outcome record writes it as `transaction.affected`.
- ~~Phase C1: `note`~~ (done, see the amendment below). `reviewSet` and result records remain.

## Amendment (Phase C1, 2026-12-06): notes

A **note** is a person's mark on the picture, kept in this journal (never in the scene file) so it survives a reopen:

```
{"v":1,"type":"note","id":"s-.../n3","author":"person","kind":"pin|region|time","text":"too white",
 "anchor":{"source":"viewport|result","x":0.42,"y":0.31,"x2":0.6,"y2":0.5,"time":12.0,"timeEnd":14.0,
           "output":{"job":"job-5","file":"renders/it3/onKick.png","sha256":"...","current":false}},
 "node":"Snare_Glow","iteration":"s-.../task-3","status":"open|sent|resolved|deleted","sentIn":"s-.../task-4","at":"..."}
```

- **One record type, restated.** Every change (text, snap, unsnap, status) appends a full `note` record with the same id;
  the fold keeps the last, as for messages. A delete is `status: "deleted"`, never a rewrite. The plan's `noteStatus`
  record is not used: one record per change is simpler to fold and to test.
- **Coordinates** are normalised to the picture's rectangle, 0..1 from the top-left; a pin is (x, y), a region the box
  (x, y)-(x2, y2), a time note has no point. `time` is the moment the picture shows: the playhead for the viewport, the
  manifest's `request.start` for a result.
- **The node is snapped, not tracked.** `node` is the name the pick found. If the scene later loses it, the note reads
  "node removed" and keeps its words and its place; it is never re-pointed. Unsnap clears it; "Snap to selected" sets it.
- **Revision.** "Request revision" starts the next iteration with the open notes in the task's briefing (the same channel
  Modify uses) and marks them `sent` with that iteration. A `sent` note whose iteration is Done is offered to resolve;
  one whose iteration did not finish (stopped, failed, declined, cut off) is open again.
- Code: `src/app/workspace_journal.*` (record, fold), `src/ui/workspace/notes_model.*` (the model, the briefing, the
  pick on a result), `notes_overlay.*` (pins and boxes over any picture, the Note tool), `notes_panel.*` (the list, the
  compose window, the result window), `CreateModel` (writes the records, `requestRevision`, `settleNotes`).
- Tests: `[ui][notes]` (test_notes_model.cpp) and the journal's own (test_workspace_journal.cpp).
