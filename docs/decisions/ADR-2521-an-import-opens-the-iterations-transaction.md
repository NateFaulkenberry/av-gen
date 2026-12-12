# ADR-2521: an import opens the iteration's transaction

Status: accepted

## Context

The tool runner opened an iteration's transaction on its first call whose tool `mutatesProject` (ADR-2153). An import
(`asset.import`, `audio.import_stem`) is a session write (`mutatesSession`): it copies a file into the project and rewrites
`assets/manifest.json`, and its compensation log can delete or restore them, but it does not change the document. When an
import was the iteration's first write it ran outside any transaction: the session does not give a session write an
implicit one either. Its files were not in the iteration's `affected` block, so the change list showed nothing of it and
the art agent had no chip. The art agent's normal order is exactly that: Blender, then import, before the engine agent
places anything. The C2 demo driver (ADR-2520) found it: step 8 saw Engine and Orchestrator chips and no Art chip, while
the same import in a revision, where the engine agent had already written, was attributed correctly.

## Decision

The runner opens the iteration's transaction on its first write of either kind: a `mutatesProject` tool, or a
`mutatesSession` one that is not a render job (the session's own rule, ADR-2159: a render writes nothing a transaction
restores) and not a `transaction.*` tool (refused to the model anyway). The import then joins the transaction like any
later write does: its files are in `affected.files` with their actors in `affected.attribution.files`, and a rollback of
the iteration deletes or restores them.

## Consequences

An iteration whose only writes are imports now has a transaction, and so a "Rollback point taken" step and an entry in
the change list; it has no document edit, so it adds nothing to the edit history. Regression test: `An import as the
iteration's first write opens its transaction` in tests/integration/test_art_lane.cpp, which fails without this change.
