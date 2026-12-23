# ADR-3194: Studio reads and writes a run's files through no link, in every lane

Status: accepted (extends ADR-3155 to the other lanes)

## Context

Studio can read what a run cannot: Claude Code's folder, the person's documents. ADR-3155 made `blender.run`'s result and
kept scene safe against a link the script plants for Studio to follow. The other lanes were checked for the same class:

| where | before |
|---|---|
| Houdini: `result.json`, the licence probe's too | opened by path: a symbolic or hard link was followed, a pipe waited on for ever, no size limit |
| Houdini: the saved scene | copied from the path the result named, checked and then copied by path; a hard link passed |
| Houdini: `runner.py`, the sandbox profile, each call's script and request, the logs | in the scratch folder a script can write. A link at the next job's folder or at the profile had Studio write over a file outside, and a changed profile or runner served the next session |
| Houdini: `art/src/houdini/<asset>.py` and the scene | written through a link left at the name or at the folder |
| Painter, Sampler: the result file, exported maps | opened by path. No agent's code runs in either |
| Designer: the renderer's output and maps | opened by path. No agent's code runs there either |
| Designer, Painter, Sampler: maps, handoffs, recipes and sources in `art/` | written through a link an earlier Blender or Houdini script left there |

## Decision

One helper, `ai/run_files`, does all of it, for every lane.

- **Read:** no symbolic link, one name only (no hard link), a regular file (opened without waiting, so a pipe is refused),
  and a named size limit. The folder is held open, so swapping it for a link changes nothing.
- **Write into `art/`:** every folder on the way is a real folder, a new file is renamed over the old one, or a link at the
  name is removed first.
- **Replacing a kept source cannot lose it.** The file that is there waits under a third name until the new one is in place,
  and only then becomes the backup. If a step fails it gets its name back, and the older backup is untouched.
- **Houdini gets Blender's shape:** Studio's files are in `<temp>/avgen-houctl-<pid>-<n>`, which a run reads and cannot
  write. Each call writes back into a new folder with a random name that Studio holds open. The scene is taken from there
  under the runner's own names, never from a path the result gives.
- **A result Studio may not read ends the Houdini session.** The process that wrote it is not kept for the next call.
- **A result over 4 MB** is answered as cut, as Blender's is.

## Consequences

- A link inside `art/` below the folder itself is refused, or replaced where a file is written. `art/` itself may still be
  one: it is the project's own.
- The kept sources and their backups have the names they had.

## Proof

`tests/integration/test_art_run_containment.cpp` (Houdini's result, scene, job folder, profile, source folder and kept
script; the helper itself), `test_art_lane.cpp` (Blender's, unchanged), `test_designer_lane.cpp` (maps through a link).
