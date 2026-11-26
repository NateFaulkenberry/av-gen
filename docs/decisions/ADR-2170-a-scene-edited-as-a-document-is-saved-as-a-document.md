# ADR-2170: a scene edited as a document is saved as a document, and a render reads it as edited

- Status: Accepted (2026-11-26), eng/engine-api-api3 (Engine API level 3 batch, phase A; S8 gaps 2 and 3,
  113-engine-architecture/04-implementation/poc/s8/S8-REPORT.md section 5)
- Code: `app/engine.{hpp,cpp}` (`ProjectSaveOptions`, `saveProject(path, options)`, `sceneFileForSave`,
  `noteSceneDocumentEdited`, `sceneDocumentEdited`, `SceneDocumentEdit`, `projectDocumentImpl`; the edit is
  forgotten by `newComposition`, `loadComposition` and `saveComposition`), `app/engine_project.cpp` (the save writes
  the scene first; `writeProjectCopy` carries an edited scene inline with `assets.scene.base`; the inline load reads
  `base`; `compareWithSaved` counts the edit), `api/document_tools.cpp` (`document.patch` reports the edit),
  `api/schema_types_project.cpp` (`assets.scene.base`), `ai/engine_tools.cpp` (`project.save` reports `scene` and
  refuses a different file in the way)
- Tests: `tests/unit/test_api_level3.cpp` (`[adr2170]`)

## Context

A project names its scene file by reference. A save writes the project document: parameter values, routes, the
timeline, and a record of the session's node set, lights, heroes, effects, cameras and staging against the scene
file (ADR-207, 276, 330, 751, 929). It never rewrote the scene file, on purpose: a scene can back several projects,
and nothing but Save Scene As wrote one.

`document.patch` (ADR-2157) edits the scene as a document: any key. The S8 PoC patched `/environment/background`
to near-black. `document.get` showed it, the render ignored it and `project.save` dropped it: no overlay carries
the background, a node's material or any other key outside those lists. `project.save_as` to another folder wrote
a project whose scene and audio pointed back into the old one. Measured on main (f1f62385f, the S7 package):
background patched to red, saved, reopened in a fresh process: `[0.02, 0.02, 0.03]`, the default.

The render half has its own cause. A render loads a snapshot (`writeProjectCopy`) written to the session's scratch
folder; the snapshot names the scene file on disk, which does not have the patch.

## Decision

1. **The engine knows a document edit happened.** `document.patch` calls `noteSceneDocumentEdited(before)` after a
   patch that changed something. The first call since the scene was last read from or written to its file keeps
   `before`. `sceneDocumentEdited()` is true while the composition is the same project's and its document differs
   from `before`, so a patch that a rollback undid is not an edit. Loading or creating a scene, a project load,
   `newProject` and a scene write forget it.
2. **A save writes the scene when it was edited as a document**, through the lossless writer (ADR-2151,
   `saveComposition`, which rebases node, environment and rig paths), to `<project folder>/<project stem>.scene.json`,
   and the project then names that file. The overlays are computed against the file just written, so they come out
   empty. A project created by `project.create {scene: "empty"}` already uses that name, so its own file is
   rewritten in place. A project whose scene lives elsewhere (a shared example scene) gets its own copy beside it:
   the shared file is never written. A different file already at that path is refused (`CONFLICT` from the tool).
   An inline composition (a session never saved) already carries its whole document, so nothing changes for it.
   `ProjectSaveOptions::writeScene` makes the save write the scene even without an edit; `project.save_as` uses it
   (ADR-2171).
3. **A snapshot carries the edited scene inline**, with `assets.scene.base`: the folder the live session resolves
   the scene's relative paths and `asset://project/` ids against. The inline load uses `base` when present, else
   the project's folder as before. Every reference in the scene then resolves exactly as it does in the session,
   without enumerating which keys hold paths. A render, a Director preview and `project.validate` without a path
   all read the session's scene as edited.
4. **A document edit is unsaved work.** `compareWithSaved` reports it (`/assets/scene`), so `project.diff_saved`
   cannot clear it as a false positive and `ifDirty` (ADR-2171) refuses to discard it.
5. The rule lives in `Engine::saveProject`, so Studio's own save writes the scene its assistant patched.

## Alternatives considered

- **`project.save {scene: "write" | "keep"}`.** Rejected: the only safe default is "write", and "keep" is the
  data loss with a name.
- **Refuse in `document.patch` what cannot persist.** Rejected: almost every key outside the node set and the
  lights would be refused, which undoes ADR-2157's one contract for scene editing.
- **A generic `sceneEdits` overlay (a diff of the scene document in the project).** Rejected: it is a second
  answer for every key the parameters already carry, it would have to diff against a canonicalised parse of the
  file at every save, and the codebase has spent seven ADRs learning that each overlay is one more place a key can
  fall through.
- **Write the scene file on every save, or whenever the scene revision moved.** Rejected: a parameter edit moves
  the scene revision, and forking a shared example scene because a node was nudged is a surprise; the overlays
  already carry those edits.
- **The snapshot's scene as a file in scratch, with its paths made absolute.** Rejected: the scene holds paths in
  many places (node assets, the environment map, the rig, entity profiles, material programs, textures, city
  libraries); `base` makes every one of them resolve as it does live with one key.

## Consequences

- After a patch, the next save writes `<stem>.scene.json`; for a project whose scene file had another name, the
  project's `assets.scene.path` changes to its own file. The result's `scene` names the file.
- Rotation spelling (ADR-2151's known drift) can make a rolled-back patch look like an edit; the save then
  rewrites the project's scene with the same scene.
- A snapshot of an edited session embeds the scene document: a larger scratch file.
- Measured with the S7 package against this branch, the same call list (`scratchpad/failonmain/run.sh`):
  background after save and reopen `[0.02, 0.02, 0.03]` before, `[1.0, 0.0, 0.0]` after.

## Revisit triggers

- Studio gains a scene editor that edits the document directly: it should report the edit the same way.
- Scenes shared between projects become a supported workflow with its own UI: the fork beside the project may need
  to be a choice.
