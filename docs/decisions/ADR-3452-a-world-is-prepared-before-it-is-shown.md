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

1. `SceneRenderer::prepareWorld` does the texture upload and the cloud noise ahead of the first frame, in pieces. The
   window's thread copies level 0 of one texture at a time, 4 MB a step, and uploads; worker threads make the compression
   key and the mip chain from the copy, because the scene a window shows can be edited or replaced while they run. At
   most 256 MB of copies are held. A changed scene starts again; nothing of the old one is kept.
   With texture compression on and nobody waiting, a texture is uploaded only compressed: it waits for the cache file or
   the encode, so the GPU never holds the RGBA8 set.
2. The window prepares an unwatched world after it is opened, about 4 ms a frame, and not while the person types, clicks
   or scrolls, a render job or an agent's task runs, a render has the GPU, or a show or output is on. It does not draw it
   (ADR-3063 stands).
3. A viewport over a world that is not ready is not drawn: the tab appears at once, says "Loading", and the
   preparation goes on from where it stood (about 30 ms a frame, 8 ms while the interface is being used). It waits for
   its workers inside that budget and for a cache file, but not for an encode: it uploads RGBA8 as a first frame does, and
   holds new encodes until the picture is up. This holds for a first view and a return, not for an
   edit made while the world is on screen.
4. `planWorldPrepare` (`app/world_prepare.hpp`) is the whole rule.
5. `asset.list` hands the walk to the caller's thread (ADR-3362). The tab keeps the list it has while it reads again.

## Consequences

- The world's textures are on the GPU a little after a project opens, even if no viewport is ever shown.
- The first drawn frame is the one it was: same chains, same upload.
- Pipelines are still compiled at first use. A cold pipeline cache (after an install or an update) is as slow as before.
- Measured on the large landscape (165 textures), in a test bench on a busy M2 Max. With the compressed cache on disk:
  today's first frame 2.4 to 3.9 s; clicked at once 0.9 to 1.6 s; clicked 1 or 3 s after opening about 0.5 s. With no
  cache: today 3.1 s, clicked at once 3.7 s. Background slices were under 8 ms in all but 2 of about 600.
- A scene whose picture is made by shader layers, with no textures or clouds (the visualizer), gains nothing from this.
  Its first draw builds pipelines, which this does not prepare.
