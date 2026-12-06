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
- **A tolerant reader.** A torn last line, a broken line, a newer version, an unknown type (notes, delegations and the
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
- Phase C1: `note`, `noteStatus`, `reviewSet` and result records.
