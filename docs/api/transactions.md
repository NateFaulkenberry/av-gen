# Transactions and rollback: what each operation's rollback restores

ADR-2153 (Engine API stage S1). This page is authored, not generated: it states the guarantee behind each
tool's `undoable` annotation, which `schemas/tool-catalogue.json` publishes. When a tool is added or its
annotations change, update this page in the same commit.

## The two kinds of transaction

- **Implicit.** A call to a `mutatesProject` tool that names no transaction runs in one of its own. If it
  fails, the session puts the project back and deletes what the call wrote (see "Files" below). The call's
  `transaction` field in the envelope names it.
- **Explicit.** `transaction.begin {label}` returns an id; calls pass it (`CallOptions::transaction`, or
  `transaction` on the wire). `transaction.commit {id}` keeps the changes as one change (in Studio, one
  Cmd+Z); `transaction.rollback {id}` puts the project back as it was at `begin`. One per session. While
  one is open, a mutating call that does not name it is refused (`FAILED_PRECONDITION`).
  A call that fails inside an explicit transaction does **not** roll the transaction back: its own files are
  removed, and the client decides what to do next.
- **Irreversible calls.** Inside an explicit transaction, a mutating call whose tool is `undoable: false` is
  refused (`FAILED_PRECONDITION`, `details.field = "irreversible"`) unless it passes `irreversible: accept`.
  Accepting marks the transaction `partial`; `commit` reports the accepted tools under `notRestorable`, and
  `rollback` reports them under `notRestored`. Studio's assistant accepts on every call, because an
  assistant task has always been able to mix an edit with a save or an import.

## Values transactions (ADR-2409)

`transaction.begin {scope: "values", parameters: [paths]}` opens a transaction whose rollback point holds only the
**base values** of the named parameters, not a snapshot of the document. Begin and rollback cost microseconds on any
project (the whole-document point costs tens of milliseconds on a large one), which is what a slider gesture needs at
mouse-down.

- A rollback restores exactly those bases (all components) and nothing else; whatever else changed meanwhile stays.
- Calls that name it are limited to `parameter.set` and `parameter.reset` on the named paths. Anything else, or another
  path, is refused (`FAILED_PRECONDITION`, `details.field = "scope"`) and changes nothing.
- Unknown paths, an empty list, `parameters` with `scope: "document"` and an unknown scope are refused at begin, and no
  transaction opens.
- `rollbackPoint` is null; `scope` reports `values`. Commit and rollback report `affected.parameters.changed` for the
  named paths only (routes, nodes and scene are empty / null).
- With Studio's history sink, a commit is one undo entry holding only those parameters' before and after values.

## What commit and rollback report (ADR-2174)

`transaction.commit` and `transaction.rollback` return `affected`, what the transaction changed (a rollback's is
what it changed back), per resource, from the two documents the transaction already holds:

| Key | Holds |
|---|---|
| `domains` | the captured domains that differ: `parameters`, `routes`, `presets`, `timeline`, `composition`, `sequence` |
| `parameters` | `{changed, added, removed}` parameter paths (a node created adds its parameters) |
| `routes` | `{added, removed, changed}`, each `{source, target, component}` |
| `nodes` | `{added, removed, changed}` composition node names |
| `scene` | `{hashBefore, hashAfter}`, the `document.get` hash of the scene document, or null without one |
| `files` | `{created, replaced, overwritten, deleted}`: commit, what the calls wrote; rollback, what it restored and deleted |
| `jobs` | the jobs started inside the transaction (empty until jobs carry session-unique ids) |

## Who did it (ADR-2405)

Every call runs as an **actor**, `{role, delegation?}`. The session names it: a Studio session (`studio`, `studio-agent`)
takes it from the in-process caller's `CallOptions::actor` (Studio's runner sets it from the attach ticket's role) and
defaults to `person` and `assistant`; every other client (`json-rpc`, `mcp`, `cli`) is `<kind>:<name from initialize>`
and `CallOptions::actor` is ignored for it. No tool argument can set it.

- `transaction.begin`/`status` report `callLog`: one entry per call that changed, wrote or started something:
  `{seq, tool, actor, ok, changes[{target, detail}], files[], job?}`.
- `actor.delegation` (Studio's assistant, ADR-2413): the id of the Claude Code `Agent` call whose subagent made the call, set
  only when the stream vouches for it (the call's `claudecode/toolUseId` descends from a delegation of the connection's own
  role); empty otherwise. No client can send it.
- `affected.attribution` (commit and rollback): `parameters` {path: actors}, `routes` [{route, actors}], `nodes`
  {name: actors}, `files` {path: actors}, `jobs` {id: actors}. A target no call named is `["unattributed"]`.
  `unnamedCalls` lists the mutating calls that named nothing (a tool without `changes`). A change target `"*"`
  (`world.generate`) attributes every target to its call. A parameter of a node is named by a call's `nodes/<node>`.
- A job's `provenance.actor` (so `output.list` items carry it); an imported asset's manifest entry `importedBy` (kept in the manifest; the result is the same on every transport)
  `asset.import`'s result).

It replaces level 2's `changedTargets`, which listed parameter values only: a transaction that added a route
reported "0 parameter value(s) changed".

## What the snapshot restores

A rollback restores the document captured at `begin` (`ai::SnapshotStore::captureDocument`):

| Restored | Not restored |
|---|---|
| parameter base values (every serialised parameter) | the source rack, the audio track, stems and feeds |
| modulation routes and chains | the environment-map path |
| presets | the transport position (the playhead) |
| the timeline (tracks and keys) | the project path, and which project is open |
| the composition (`Composition::toJson`: nodes, lights, environment, post, kept keys; ADR-2151) | files on disk (see "Files") |
| the sequence (shots, markers, overlays) | the live-quality ceilings and settings |
| the shader layers (`projectBlocks.shaders`: each layer's file, stage, enabled flag and input values; ADR-3186) | |
| | the Director's kept evaluations (`Engine::directingEvaluations`) |

A rollback is a restore, not a reverse diff: whatever else changed the same domains while the transaction
was open (a person editing in Studio's panels) is put back too.

## Revisions: what "unsaved changes" means (ADR-2154)

`session.info` reports `revisions {project, scene, savedAt, dirty}`, and every transaction result carries them
too. `dirty` is `project != savedAt`: something authored happened since the last save, open or new project.

| Event | `project` |
|---|---|
| A successful `mutatesProject` call outside an explicit transaction | bumped once, after its implicit transaction commits |
| A call inside an explicit transaction | the first one that changes a clean project bumps it once, so `dirty` is true from then on (a request that runs for minutes has edited the project the whole time); the calls after it are not bumped; `transaction.commit` bumps once if any call changed the project |
| `transaction.rollback`, or a failed call's implicit rollback | put back to what it was at begin: as clean or dirty as before. A save made inside the transaction leaves it dirty (the disk holds the middle of the transaction) |
| A failed or refused call | not bumped |
| A call that already moved the counters itself (`project.save`, `project.open`, a command Studio's sink pushed onto the edit history) | not bumped again |
| An edit in Studio (the edit history: commit, undo, redo) | bumped; an undo back to the saved state is clean again |
| The engine's own writebacks (entities walking, world-effect parameter writebacks, a rebuild's defaults) | never bumped |
| `project.save`, `project.save_as` | `savedAt = project` |
| `project.open`, `project.create`, `project.close` | a fresh base, clean |

`scene` moves with every authored change to the composition (structural and `scene.*` calls). A revision says
"something authored happened", not "a save would write different bytes": a value edited and then set back is
dirty until `project.diff_saved` (the expensive serialise-and-compare, on demand only) finds nothing different
and clears it. `diff_saved` also reports a difference no revision recorded (`unrecorded`, with its paths): a
writer that bypassed both the Session and Studio's edit history.

## Files

Each tool reports the files it writes; the session keeps a compensation log.
On a rollback, or when the call itself fails:

1. A file the call **created** is deleted, unless:
   - the project or scene as restored, the engine's audio or environment path, or the project or scene file on
     disk names it (a save made inside the transaction cannot be un-written, so what it points at stays);
   - another transaction depends on it (another session imported the same file and was given this copy), or a
     use outside any transaction or by a transaction that committed pinned it;
   - it is a render output (artefacts are never deleted by a rollback).
2. A file the call **replaced** whose previous bytes it kept (the project's `assets/manifest.json`) gets those
   bytes back, under the same "another transaction" rule.
3. A file the call **overwrote** without keeping a copy (an import over an existing file of the same name) is
   left as it is now and reported under `notRestored.files`.
4. A file that existed before the transaction is never deleted: a tool reports `created` only for a path that
   did not exist when it wrote it.

The rollback result lists `files.deleted`, `files.restored` and `files.kept` (each kept file with its reason).

## Per tool

Read-only tools (execution class `read`) change nothing and have nothing to roll back. The rest:

| Tool | Class | `undoable` | A rollback restores | A rollback does not restore |
|---|---|---|---|---|
| `parameter.set`, `parameter.reset` | instant | yes | the base value | — |
| `scene.set_node_transform`, `scene.set_node_visible` | instant | yes | the node's parameters | — |
| `camera.set` | instant | yes | the camera parameters (and mode) | — |
| `environment.set` | instant | yes | the atmosphere parameters | — |
| `modulation.set_depth` | instant | yes | the route's amount | — |
| `modulation.create`, `modulation.set_route`, `modulation.remove` | rebind | yes | the route list, re-bound; a route's chain, op, polarity, component, source and target (ADR-2429). A create or an edit that does not bind is refused and leaves the list as it was | — |
| `sequencer.add_keyframe`, `sequencer.remove_track`, `sequencer.move_key`, `sequencer.delete_key` | rebind | yes | the timeline | — |
| `sequence.add_marker`, `sequence.add_shot`, `sequence.add_overlay` | rebind | yes | the sequence, re-installed | — |
| `scene.create_node`, `scene.delete_node`, `scene.set_parent` | structural | yes | the composition and its parameters | the model file a created node uses (it is the import's, not the node's; the node's use of it keeps it through another transaction's rollback, and a project saved naming it by id or path keeps it through this one's) |
| `field.create` | structural | yes | the composition | — |
| `document.patch` | structural | yes | the scene document as it was before the patch (the composition and its parameters, through the snapshot), with the session's overrides and routes as they were. A refused patch (an operation that does not apply, a new schema error or unknown key, a document the parser refuses) changes nothing, inside or outside a transaction; a failure inside the install puts the pre-patch document back itself (ADR-2157). `dryRun` changes nothing | entity simulation state: the rebuild restarts it, and so does the rollback's |
| `document.patch` (`document: project`) | structural | yes | every block the patch can write, as it was: `live`, `feeds`, `assets.stems`, `assets.audio` (the clip list), `transport` (tempo, beat anchor, loop), `render`, `pathtrace`, `cameraShotSpans`, `effects`, `sources` (**the source rack**, with its parameters) and `sequence` (ADR-2397). A refused patch changes nothing; a block that fails to install puts the blocks already installed back. Refused while a show runs, for every client | the files a stem or clip names (a rollback restores the list, not the bytes); blocks outside the table, which the patch refuses |
| `document.get`, `document.validate`, `project.validate` | read (validators: job) | — | nothing to restore: they build any private engine they need and write only scratch files, which they remove | — |
| `world.generate` | structural | yes | the composition (the terrain's ecology) | — |
| `project.restore_snapshot` | structural | yes | the document before the restore | — |
| `asset.import` | session | no | the copied model, texture or environment (with `ifExists: "version"`, the `<name>-<n>` copy) and its glTF dependencies are deleted, and `assets/manifest.json` gets its previous bytes back (or is deleted when the import created it), under the file rules above. A duplicate import copies nothing; it records a use of the existing file, so that file outlives a rollback of the import that made it while this one depends on it. Each copy is written under a dot-name and renamed into place (ADR-2156), so a failed or interrupted copy never sits at the name its id resolves to | nothing it overwrote: since ADR-2173 an import never writes over a different file of the same name; a manifest rewrite that upgraded a version 1 file is undone with the rest (the old bytes come back). Not staged until commit: the returned id must resolve inside the same transaction (ADR-2156, Staging) |
| `asset.import_audio` | rebind | yes | the project's audio arrangement (`assets.audio`, ADR-2397) and the engine's loaded track. The copy is never written over another file (the same bytes are reused, different bytes go to `<name>-<n>`), so an undo finds the previous track as it was. A rollback deletes a copy its transaction made when nothing names it; an undo through the edit history leaves it in the project | — |
| `audio.import_stem` | rebind | yes | the stem list (`assets.stems`, ADR-2397), through the snapshot and the edit capture, so it is recorded by the implicit transaction and is one history entry (ADR-2431). A rollback deletes the copied stem and gives `assets/manifest.json` its previous bytes back, under the file rules above (nothing names the copy once the list is restored); an undo through the edit history leaves the file in the project, and the redo finds it. A duplicate import (the same bytes already in the project's assets) copies nothing and records a use. The copy is written under a dot-name and renamed into place, and never over another stem's file: a name in use gets `-2`, `-3`, ... (ADR-2158) | the stem.<key>.* signals it declared: the bus cannot undeclare a name, so they stay listed and read inactive, exactly as after `audio.remove_stem` |
| `audio.remove_stem` | rebind | yes | the stem list (a rollback or an undo puts a removed stem back, its gain, offset and role included); the file always stayed in the project's assets | the removed stem's signals stay declared and read 0 until the stem is analysed again |
| `project.save`, `project.save_as` | session | no | `project.save_as`'s copies of the old folder's files are deleted when the call itself fails, under the file rules above | the written project and scene files (a save writes the scene file when the scene was edited as a document, and `save_as` always does, ADR-2170); `save_as` files it replaced with `ifExists: "overwrite"` |
| `project.close` | session | no | — | the closed session's document, as `project.open` |
| `project.create`, `project.open` | session | no | — | the replaced session, and the files `project.create` wrote (the project file and, with `scene: "empty"`, `<stem>.scene.json`; they are never deleted by a rollback). A rollback after one restores the **old** project's document into the newly opened engine: do not open or create a project inside a transaction you may roll back |
| `sequencer.set_playhead` | session | no | — | the transport position |
| `performance.set_live_quality` | session | no | — | the live-quality settings |
| `performance.optimize_scene`, `performance.apply_low_risk_optimizations` | job | no | — | the live ceilings they add to the project when the child process answers |
| `performance.profile_scene`, `performance.benchmark_before_after` | job | no | — (read-only: a scratch copy in a child process) | — |
| `director.record_plan` | job | no | — (it proposes; nothing changes until a person approves, and the approval is its own transaction) | — |
| `director.evaluate` | job | no | — | the evaluation record it keeps with the plan |
| `transaction.begin`, `transaction.commit`, `transaction.rollback` | session | no | they are the mechanism; never wrapped in a transaction | — |
| `transport.set_policy`, `transport.step` | session | no | — | the time policy; the world time a step advanced |
