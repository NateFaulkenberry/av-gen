# ADR-2174: a transaction reports what it affected, per resource

- Status: Accepted (2026-11-26), eng/engine-api-api3 (Engine API level 3 batch, phase A;
  05-ui-readiness/04-job-result-lifecycle.md P2-c)
- Code: `ai/transaction.{hpp,cpp}` (`SnapshotStore::affected`), `api/session.{hpp,cpp}` (commit and rollback;
  `OpenTransaction::jobs`), `api/session_tools.cpp` (the output schema), `api/compensation.{hpp,cpp}`
  (`replacedFiles`), `ai/orchestrator.cpp` (the task's change list reads `affected`)
- Tests: `tests/unit/test_api_level3.cpp` (`[adr2174]`)

## Context

`transaction.commit` reported `changedTargets`, `SnapshotStore::changedParameters` over the `parameters` object
alone. A transaction that added a route, created a node or patched the environment reported "0 parameter value(s)
changed"; a rollback reported only files.

## Decision

`transaction.commit` and `transaction.rollback` return `affected`, computed from the two documents the
transaction already holds (`OpenTransaction::before` and a capture at the end; a rollback diffs the state it undid
against the state it restored): `domains` (the captured domains that differ), `parameters {changed, added,
removed}`, `routes {added, removed, changed}` (a route identified by source, target and component, the n-th when
several share them), `nodes {added, removed, changed}` by name, `scene {hashBefore, hashAfter}` (the
`document.get` hash), `files {created, replaced, overwritten, deleted}` from the compensation log, and `jobs`.
`changedTargets` is removed, with no alias (ADR-441). `jobs` stays empty until phase B gives jobs session-unique
ids. Studio's task outcome keeps its list of changed parameter paths, now read from `affected.parameters`.

## Alternatives considered

- **Keep `changedTargets` beside `affected`.** Rejected: two answers to one question (ADR-441).
- **A per-tool change log.** Rejected: the envelopes already carry `changes`; the documents are the complete record.

## Consequences

- A breaking output change, caught by T5 until the bump (ADR-2172).
- The diff costs two JSON walks of documents already in memory.
- Not done (P2-c): `revision` in every envelope, and a record of closed transactions for `transaction.status`.
