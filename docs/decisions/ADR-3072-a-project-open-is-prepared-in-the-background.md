# ADR-3072: a project open is prepared on a worker, then committed on the main thread

Status: accepted (2026-12-19), eng/project-loading-s3

## Context

Opening a project froze the window for the whole load. `Engine::loadProject` rewrites the live engine stage by stage,
so it runs on the main thread. After steps 1 and 2 (ADR-3065..3071), Neon Dreams still held one frame for about 2.3 s
with a warm analysis cache, and longer cold. On a big project's first open that is several seconds of a window that
does not draw, and in a show, a cue that freezes the picture.

Loading a second `Engine` on a worker and swapping it in would move all of that off the main thread. But the API host,
the edit history, the panels, the control hub, the live audio player and the renderer all hold the engine by
reference. That swap is a large refactor of its own.

## Decision

An open has two phases.

**Prepare, on a worker (`app::ProjectPrepare`, `app::prepareProject`).** The worker reads the project document as the
load does and builds what is expensive and does not belong to the live engine, into objects nothing else can see:

- the song's arrangement, decoded, mixed and analysed with the engine's configuration, and its timbre;
- each stem's analysis, at the tier the project's feeds give it;
- the composition, loaded and attached against a scratch `AssetRegistry`, `ParameterSet` and `Modulator`, which
  loads the glTF scenes, the procedural nodes' mesh assets and images, and fills the procedural and LOD memos.

Meanwhile the open project keeps playing and drawing, and the Opening surface (Studio) or the canvas pill names the
stage.

**Commit, on the main thread.** `Engine::adoptPrepared` takes the prepared scenes and images into the engine's
registry and the decoded files into its `ClipSources`. Then the unchanged `Engine::loadProject` runs and finds all of
that done: the analyses through the analysis cache (ADR-3071), the assets and files through the adopted entries. A
prepared item the load does not ask for is a cache entry nobody reads, so the project that opens is the one a plain
load opens. The offline renderer never prepares.

**Both doors prepare.**

- Studio's project flows hold their `project.open` call in `ProjectHooks::prepareOpen` until the prepare is done, then
  issue it.
- The application's own opens (`beginOpen`: the menus, set-list cues, drops, `--open-sequence`) wait in
  `servicePendingOpen`.
- An assistant's `project.open` stays a synchronous load, because its reply says what opened.

**The rules while it prepares.**

- The open project stays fully usable.
- An edit made after the unsaved-changes question was answered is never discarded silently. The application's opens
  ask again before the swap; Studio's call goes out with `ifDirty: "refuse"`.
- A project installed by someone else in the meantime is not replaced behind the save gate: the application's open is
  cancelled with a status line, and Studio's refuses if that project has unsaved work.
- A second open replaces the first. The earlier worker is cancelled at its next step and retired, never joined on the
  main thread while it runs.
- The prepare decides nothing. Any failure in it stops it quietly, and the load reports errors exactly as before.
- `AVGEN_BACKGROUND_OPEN=0` restores the synchronous open.

## Consequences

- The window keeps drawing for the length of the prepare. The swap still holds one frame for the engine's own install
  (parameters, scene registration and flatten, layers, timeline, the saved baseline) and the new project's first
  update and frame. That remainder would only go with the full Engine swap.
- The total time to the new project's first frame is the prepare plus the commit. The prepare overlaps nothing the
  old path did, so the total stays close to the synchronous open's. Measured on a large project (3 reps, medians):
  the main-thread block at the swap went from 2.5 s to 1.9 s warm and from 4.6 s to 2.3 s cold; the time to the
  first frame went from 2.5 s to 2.9 s warm and from 4.6 s to 4.1 s cold.
- The scene's load messages are logged twice, once by the prepare and once by the commit. The person's warnings come
  from the commit only.
