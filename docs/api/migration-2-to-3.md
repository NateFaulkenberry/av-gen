# Moving a client from API level 2 to API level 3

API level 3 is one batch of breaking changes (ADR-2150's policy: a break raises `kApiLevel` once). A client reads
the level from `initialize` (`result.api`) or `avgen --describe version`, and should refuse a level it was not
written for. This page lists every change a level-2 client meets, with what to send instead. In the catalogue
(`schemas/tool-catalogue.json`, `tools/list`'s `avgen/since`) every tool whose contract changed at this level has
`since: 3`.

## Changes to calls that used to succeed

| Tool | Level 2 | Level 3 | What to do |
|---|---|---|---|
| `project.open`, `project.create` | replaced a project with unsaved changes without a word | refused with `FAILED_PRECONDITION`, `details {dirty: true, file, revisions}`, and nothing changes | save first (`project.save`), or pass `ifDirty: "discard"`. A value edited and set back to its saved value is not unsaved work |
| `project.save_as` | wrote over any file at the path | refused with `CONFLICT`, `details.path`, unless the path is the open project's own file | pass `ifExists: "overwrite"` to replace it |
| `project.save_as` | wrote only the project file; its scene and audio pointed back into the old project's folder | writes `<name>.scene.json` beside the new project and copies the files the project uses from its old folder (the `assets/` tree with its manifest, imported audio, stems) to the same places; the new project names only its own folder | nothing, unless you relied on the fork sharing the old scene file. The result gains `scene`, `copied` and `previous` |
| `project.create` | refused an existing file (`CONFLICT`) | the same, and `ifExists: "overwrite"` now replaces it; the result gains `replaced` | nothing |
| `project.save` | wrote the project file only, so a scene edit with no parameter behind it (`document.patch` of `/environment/background`, a node's material, any other scene key) was lost | when the scene was edited as a document since it was last read or written, also writes it to `<project name>.scene.json` beside the project, and the project then names that file; the result gains `scene` (the file written, or null) | nothing. A different file already at that path is refused with `CONFLICT`; `project.save_as {path, ifExists: "overwrite"}` is the way past it |
| `asset.import` | a different file under a name the project already had silently replaced the project's copy (`duplicate: false`, no warning) | refused with `CONFLICT`, `details {id, path, existingSha256, sha256}`; nothing is written | pass `ifExists: "version"` to import it beside the old one as `<name>-2<ext>` (the result's `versionOf` names the old id), then point the nodes at the new id with `document.patch` |
| `asset.get` | walked the asset catalogue (capped at 2,000 records) and answered `NOT_FOUND` for a real file past the cap, for example in a copied project folder under a busy read root | resolves the id or path and classifies that one file. `NOT_FOUND` means no file; a file of a kind the engine does not list is `UNSUPPORTED` | treat `UNSUPPORTED` as "not an asset" |
| `modulation.create` | took the smoothing as flat inputs: `attackMs`, `decayMs`, `envelope`, `envelopeFallPerSecond` | those inputs are gone (an unknown input is `INVALID_ARGUMENTS`); the route's processor chain is one `chain` object with the keys a project file's route has under `"chain"`: `delayMs`, `gain`, `offset`, `curve`, `curveAmount`, `clampEnabled`/`clampMin`/`clampMax`, `threshold` (`gate`, `binary`, `subtract`)/`thresholdLevel`, `attackMs`, `decayMs`, `envelope`, `envelopeHoldMs`, `envelopeFallPerSecond`, `remapEnabled`/`remapInMin`/`remapInMax`/`remapOutMin`/`remapOutMax`, and the rest | `{"attackMs": 20, "decayMs": 250}` becomes `{"chain": {"attackMs": 20, "decayMs": 250}}`. A threshold, a delay or a gain beyond the ±8 `amount` is now one route, not three to five |
| `modulation.list` (and `modulation.create`'s result) | reported `smoothing {attackMs, decayMs}` when set | reports every route's whole `chain` | read `chain.attackMs` |
| `transaction.commit` | `changedTargets`: the parameter values that changed | `changedTargets` is gone; `affected {domains, parameters {changed, added, removed}, routes {added, removed, changed}, nodes {added, removed, changed}, scene {hashBefore, hashAfter}, files {created, replaced, overwritten, deleted}, jobs}` | read `affected.parameters.changed` (plus `added` and `removed` for what `changedTargets` also listed). A transaction that only added a route now reports `domains: ["routes"]` |
| `transaction.rollback` | no change summary | `affected`, the same shape, for what the rollback changed back | nothing |

## Additions

- `project.close {ifDirty}`: the session drops its project and holds an empty untitled one; nothing is saved. It
  is refused with unsaved changes unless `ifDirty: "discard"`, and closing with no project file open changes
  nothing.
- The project document's `assets.scene` may carry `base` beside `inline`: the folder an inline scene's relative
  paths and `asset://project/` ids resolve against. Only a session's snapshot copies (what a render loads) write
  it; a client never needs to.
- A render (`render.capture`, `render.start`) and `project.validate` without a path read a session whose scene
  was edited as a document with that edit in it. At level 2 they read the stale scene file, which is why a patched
  background did not render.
- `docs/api/README.md` documents the six default routes of a new project, the units, and what a route computes
  (op order, the chain's stages).

## For the S8 client (`poc_client.py`)

- Every `modulation.create` with `attackMs`/`decayMs` moves them under `chain`. The threshold constructions (an
  `add` of the signal, an `add` of a negative constant from `stem.bass.active`, a `max` with the rest level) can be
  one route each with `chain {threshold: "subtract", thresholdLevel, gain}`, and the travelling shockwave can use
  `chain.delayMs` instead of growing attack times.
- The `document.patch` of `/environment/background` now persists through `project.save` and renders; the
  exposure workaround is no longer needed.
- `asset.import` of the revised `fins_glow.glb` into a project that already has one answers `CONFLICT`; pass
  `ifExists: "version"` and create the node from the returned id.
- A rebuild "from an empty folder" calls `project.create` on a fresh session, so `ifDirty` does not arise; a
  client that re-creates a project in place passes `ifExists: "overwrite"`.
- Job ids are opaque strings now, the lock wait no longer needs a retry around `job.wait`, and signal polling while
  stepping sees the kicks (`fired`).

## Jobs and renders

| Where | Level 2 | Level 3 | What to do |
|---|---|---|---|
| job ids (`render.capture`, `render.start`, `job.*`, the envelope's `job`) | `job-N`, restarting at 1 in every session and process | `<session uid>/job-N`, e.g. `s-20261126T090000Z-4242-1/job-3`; the session's uid is in `initialize` (`session.uid`) and `session.info` (`uid`) | treat the id as an opaque string; do not parse it. Another session's id is `NOT_FOUND` |
| `render.capture` / `render.start` result, the job record and its `result` | `snapshot`: the scratch path of the project copy | `snapshot` is gone; `provenance` says what the job renders: `engine`, `session {uid, client}`, `project {file, revision, sceneRevision, dirty}`, `transaction` (null, or `{id, label, state}`, the state following a later commit or rollback), `documents {scene, project}` (the hashes `document.get` reports), `snapshot {path, sha256, bytes}`, `render {tier, tierSource, history}` | read `provenance.snapshot.path` if you used it; compare `provenance.documents.scene` with `document.get`'s `hash` to know whether an output shows the scene as it is |
| a job waiting for another process's GPU lock | phase `waiting for the GPU lock (held by ...)`; `job.wait` returned at `timeoutMs` with the job still `preparing` | phase `waiting for the GPU lock`, with `waitingForLock: true` and `lockHolder`; `job.wait` does not count that time against `timeoutMs` (the wait for the lock has its own limit, `AVGEN_GPU_LOCK_TIMEOUT`, after which the job fails `BUSY`) | branch on `waitingForLock`, not the phase text; a `job.wait` may now block past `timeoutMs` while another process renders |
| `transaction.commit` / `rollback` | `affected.jobs` empty | the jobs started inside the transaction | nothing |
| `modulation.create` / `modulation.list` | `bound: true, warnings: []` for a route the log called dead | each route has `liveness {verdict: live, dead or hazard, findings}`; a new dead or hazardous route adds `route.dead` / `route.hazard` to the envelope's `warnings` | read the verdict instead of watching the log |
| `signal.list` on a stepped host | an event signal always read 0 | an event signal has `fired`, and `value` is the strength it carried in the frame just stepped | nothing |
| `render.probe` | the rectangle of the node's whole bounding box | the rectangle of the node's projected vertices (`rectangleFrom: geometry`; `bounds` for a node with no meshes) | expect tighter rectangles |
| `sequence.get_state.audio.tempoBpm` | the last analysis frame's (0 before any frame) | the tempo in force, with `tempoSource` | nothing |
| `scene.get_summary`, `camera.get`, `audio.get_analysis` on `avgen serve` | what the last frame left (the default camera after `camera.set`; "start the transport") | the state now: a host that runs no frames evaluates the current instant before answering | nothing |

Additions: `output.list {under?, job?, verify?, limit?}` finds render results from any session through the
`avgen-render` manifest every job that wrote a file leaves beside it (`<folder>/avgen-render.json` for a
sequence, `<file>.avgen-render.json` for a capture or a video); 37 more tools publish an output schema
(`schemas/tool-catalogue.json`).
