# ADR-3452: a world is prepared before it is shown, and listing a project's files does not hold a frame

Status: accepted (fix/inspect-opens-fast). Builds on ADR-3063, ADR-3374 and ADR-3362.

## Context

The owner: the Inspect tab takes a while to appear after clicking it, in two very different projects.

Home, Overview and Create show no viewport, and an unwatched world is not drawn (ADR-3063). Projects open into those, so
the click on Inspect (or Advanced) was the first frame of the world, and everything a first frame does ran in it, on the
window's thread, before the tab could be shown. Measured headless at 1920x1080 on an M2 Max, machine busy: a large
landscape 2.4 s with a warm pipeline cache and 12.3 s with a cold one; a flat shader visualizer 0.28 s warm and about
6.7 s over two frames cold. Warm, the landscape's main thread spent over half of the frame waiting for texture mip
chains, then writing textures, then making the cloud noise.

Separately, the Assets tab's `asset.list` walked the project's files on the window's thread (about 100 ms for a project
with 1,800 files in `renders/`).

## Decision

1. `SceneRenderer::prepareWorld` does the texture upload and the cloud noise ahead of the first frame, in pieces. The mip
   chains are built on worker threads from copies of level 0 (at most 8 textures or 96 MB a batch), because the scene a
   window shows can be edited or replaced while they run. A changed scene starts again; nothing of the old one is kept.
2. The window prepares an unwatched world after it is opened, about 4 ms a frame, and not while the person types, clicks
   or scrolls, a render job or an agent's task runs, a render has the GPU, or a show or output is on. It does not draw it
   (ADR-3063 stands).
3. A viewport over a world that is not ready is not drawn: the tab appears at once, says "Loading", and the
   preparation goes on from where it stood (about 8 ms a frame). This holds for a first view and a return, not for an
   edit made while the world is on screen.
4. `planWorldPrepare` (`app/world_prepare.hpp`) is the whole rule.
5. `asset.list` hands the walk to the caller's thread (ADR-3362). The tab keeps the list it has while it reads again.

## Consequences

- The world's textures are on the GPU a little after a project opens, even if no viewport is ever shown.
- The first drawn frame is the one it was: same chains, same upload.
- Pipelines are still compiled at first use. A cold pipeline cache (after an install or an update) is as slow as before.
- Measured on the large landscape, compressed textures with a warm file cache: first frame 1.5 s without preparing and
  0.27 s with it; preparing takes 3.7 s at 4 ms a frame (longest single step 33 ms). Before a viewport is first drawn the
  textures held can be larger than after it, because compressed versions are swapped in while drawing (874 MB against
  461 MB here).
- A scene with no textures and no clouds (the visualizer) gains nothing from the preparation.
