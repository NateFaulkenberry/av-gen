# ADR-2523: the call log names files as the file log does

Status: accepted

## Context

A transaction's `affected.attribution.files` (ADR-2405) names, for each file the transaction created, replaced,
overwrote or deleted, the actors whose calls named it. The two sides used different names for the same file. The
compensation log, which `affected.files` comes from, keys every file by its resolved path (`weakly_canonical`). Each
call-log entry recorded the path as the tool reported it. On macOS `/tmp` and `/var` are links into `/private`, so a
project reached through either one recorded `/var/.../assets/models/part.glb` in the call log and
`/private/var/.../assets/models/part.glb` in `affected.files`. No call matched, and every file the transaction wrote
read "unattributed". The C2 demo's GPU test (ADR-2520) passed with its folders under the home folder and failed with
them under the temporary folder: step 8 saw "Unattributed 4" and no Art chip. This was not a regression from the
write-hardening work (ADR-2530). It shows only when the project's path has a link in it.

## Decision

`CompensationLog::keyOf(path)` is the one rule for naming a file: the resolved path, or the path as given when it cannot
be resolved. The session's call log records each file under that key, so attribution compares like with like.

## Consequences

A project in a linked folder (the temporary folder, or a person's own link) gets the same change-list chips as one in a
plain folder. Regression test: `An import into a project reached through a symlinked folder is attributed to its
actor` in tests/unit/test_api_actor.cpp, which fails without this change ("unattributed").
