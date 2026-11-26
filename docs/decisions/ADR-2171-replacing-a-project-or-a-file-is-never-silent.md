# ADR-2171: replacing a project or a file is never silent; project.close; save_as is self-contained

- Status: Accepted (2026-11-26), eng/engine-api-api3 (Engine API level 3 batch, phase A;
  05-ui-readiness/02-project-lifecycle.md G3 and G4, S8 gap 3)
- Code: `ai/engine_tools.cpp` (`ifDirtyInput`, `ifExistsInput`, `dirtyRefusal`, `existsConflict`, `folderCopies`;
  `project.open`, `project.create`, `project.save_as`, the new `project.close`), `app/engine{.hpp,_project.cpp}`
  (`relocateProjectFiles`), `ai/orchestrator.cpp` (Studio's assistant passes the level-2 behaviour explicitly)
- Docs: `docs/api/README.md`, `docs/api/transactions.md`, `docs/api/migration-2-to-3.md`
- Tests: `tests/unit/test_api_level3.cpp` (`[adr2171]`)

## Context

`project.open` and `project.create` replaced a project with unsaved changes without a word; `project.save_as`
wrote over any file at its path, though `project.create` refused the same path. Studio's menus have a close gate;
its assistant and every external client go through the Session and bypassed it. There was no way to stop holding a
project except opening another. And `save_as` into another folder produced a project that pointed back at the old
one (S8 round 1, gap 5): its scene and audio were `../../project/...`.

## Decision

1. **`ifDirty: "refuse" | "discard"`** on `project.open`, `project.create` and `project.close`, default `refuse`.
   With unsaved changes (the revision counters, or a scene edited as a document, ADR-2170) the call is refused
   with `FAILED_PRECONDITION`, `details {dirty: true, file, revisions}`, recovery "project.save (or save_as), or
   ifDirty: discard", before anything changes. When the counters say dirty, the one serialise-and-compare
   (`compareWithSaved(Report)`, ADR-440) runs first, so an edit set back to its saved value is not refused.
2. **`ifExists: "refuse" | "overwrite"`** on `project.create` and `project.save_as`, default `refuse`: a file at a
   path the call would write is `CONFLICT` with `details.path`, and nothing is written. For `save_as` the open
   project's own file is not a conflict. `project.create` reports `replaced`.
3. **`project.close {ifDirty}`** is File > New's engine call (`newProject`), with the asset cache released
   (ADR-1392). It returns `{closed, discarded, released, revisions}`; with no project file and no unsaved work it
   changes nothing. Class `session`, destructive, `undoable: false`, like `project.open`.
4. **`project.save_as` is self-contained.** It always writes the scene document beside the new project
   (`ProjectSaveOptions::writeScene`, ADR-2170). When the new folder differs from the old project's, it copies the
   files the project uses from the old folder -- the whole `assets/` tree with its manifest (so every
   `asset://project/` id still names its bytes), and every other referenced file under the folder (imported audio,
   stems, an environment) -- to the same relative paths, refusing a different file in the way unless `overwrite`.
   Then `Engine::relocateProjectFiles(old, new)` points every in-memory reference under the old folder at the copy
   (audio, clips, stems, environment, shader layers, node assets, the light rig, and the folder unresolved
   references are relative to), and the save writes the documents against the new folder. Nothing is reloaded:
   the copies are the same bytes. Files outside the old folder are referenced where they are. The copies go
   through the call's compensation log, so a failed `save_as` removes them and moves the references back. The
   result reports `scene`, `copied` and `previous`.
5. **Studio's assistant keeps its level-2 behaviour** by saying so: the orchestrator adds `ifDirty: "discard"` to
   `project.open/create/close` and `ifExists: "overwrite"` to `project.save_as` when the model did not choose.
   Whether an assistant's discard should ask the person is Studio's question (05-live-safety.md).

## Alternatives considered

- **Guard only the assistant.** Rejected: every external client has the same exposure, and S8's client was one.
- **`save_as` reloads the new project** (what Studio's Save As does after its bundle). Rejected: it costs a full load
  with audio analysis, moves `projectGeneration` (Studio resets its workspace), and a reload that fails late loses
  the session; relocating references the copies make true is exact.
- **`save_as` copies only the referenced files, with the manifest rewritten.** Rejected for now: the manifest's
  entries, the stems' and every asset id would need rewriting; copying `assets/` whole keeps every id valid. A
  project with many unused imports copies them too.

## Consequences

- A level-2 client that opened or created over unsaved work, or forked over an existing file, now gets a refusal;
  `docs/api/migration-2-to-3.md` says what to send. These are behavioural breaks: the baseline detector does not see
  them (the inputs are optional), and the API level rises for the batch.
- Measured with the S7 package against this branch (`scratchpad/failonmain/run.sh`): an open over unsaved work
  `success` before, `FAILED_PRECONDITION` after; `save_as` to another folder wrote no scene, named the old folder
  once and copied nothing before; wrote `fork.scene.json`, named it zero times and copied the assets after.

## Not done here (02-project-lifecycle.md)

- **UNTITLED is still never dirty** (G4): before the first open or save every edit moves `savedAt`, so `ifDirty`
  cannot protect a never-saved session's work. Changing it changes ADR-440's start-up rule, which Studio
  (`application.cpp`, stage S10) has to take up.
- Lifecycle calls refused inside an explicit transaction even with `irreversible: accept` (G6); atomic save through
  a temporary file (G7; the save now checks its stream); relinks and document identity (G8); `engine.requires` (G5).
