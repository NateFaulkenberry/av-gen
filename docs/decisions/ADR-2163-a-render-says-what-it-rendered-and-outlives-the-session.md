# ADR-2163: a render says what it rendered, and its result outlives the session

- Status: Accepted (2026-11-26), eng/engine-api-api3 (API level 3, phase B; 04-job-result-lifecycle.md P1-a, P1-b,
  P2-b and P2-c's `jobs`)
- Code: `api/render_tools.cpp` (`provenance` at submit, `provenanceSchema`, `output.list`), `api/jobs.{hpp,cpp}`
  (`JobRecord::provenance`; the manifest constants and `renderManifestPath`), `api/engine_host.cpp`
  (`writeRenderManifest` when a job that wrote anything ends), `api/session.{hpp,cpp}` (`recordJobInTransaction`,
  `markTransactionJobs`, `documentHash`), `api/document_tools.cpp`
- Tests: `tests/unit/test_api_jobs.cpp` (`[adr2163]`)

## Context

A render's result did not say what it rendered: the only link was `snapshot`, a scratch path that dies with the
session. Records die with the session; outputs do not, and nothing on disk said what an output was. A render inside
a transaction that was then rolled back showed a state that no longer exists, and nothing said so.

## Decision

1. **Provenance, fixed at submit** on the host thread: `engine` (`api::version()`), `session {uid, client}`,
   `project {file, revision, sceneRevision, dirty}`, `transaction` (null, or `{id, label, state}`), `documents
   {scene, project}` (the hashes `document.get` reports, through one `documentHash`), `snapshot {path, sha256,
   bytes}` and `render {tier, tierSource, history}` with the EFFECTIVE tier (the project's when the call names none).
   It is in the submit result and the record. The top-level `snapshot` (submit, record, result) is removed: it is
   `provenance.snapshot.path`.
2. **The transaction's jobs.** A job submitted while an explicit transaction is open joins it: `affected.jobs` on
   commit and rollback lists them (ADR-2174), and each job's `provenance.transaction.state` becomes `committed` or
   `rolled-back`.
3. **The `avgen-render` v1 manifest**, written by the host when a job that wrote anything ends (succeeded,
   cancelled or failed): `<folder>/avgen-render.json` for a sequence, `<file>.avgen-render.json` for a capture or a
   video, through a dot-name and a rename, replacing an earlier one at the same place. It holds the record's id,
   tool, kind, state, request, provenance, outputs (paths relative to the manifest, with sha256 and bytes), frame
   and sequence hashes, timing, warnings, error and times.
4. **`output.list {under?, job?, verify?, limit?}`** (read; `PathPolicy::forRead`) finds manifests under a folder
   (default the project's), six levels deep, skipping `assets/` and dot folders, newest first. Each entry has
   `current` (its scene hash is the open scene's) and its files with `present`, and with `verify` `matches`.

## Alternatives considered

- **A job database.** Rejected: a second source of truth beside the files; the manifest travels with the output.
- **Keep `snapshot` beside provenance.** Rejected: ADR-441, and the path is meaningless after the session.

## Consequences

- The documents' hashes cost a `toJson` and a `projectDocument` per submit: milliseconds against a render.
- `current` is computed against the scene only: a project-side change (a route) is not reflected; the project
  hash is in the provenance for a client that wants it.
