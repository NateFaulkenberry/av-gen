# ADR-1805: In the live editor, pipelines first needed mid-performance compile in the background

- Status: Accepted (eng/qa-pass-2, 2026-10-27)
- Code: `src/gpu/pipeline_compile.{hpp,cpp}` (`startBackgroundRenderPipeline`), `src/rendering/procedural_renderer.cpp`
  (`ensureUnlitPipelines`, `ensureRefractPipelines`, `refractionReady`), `src/rendering/scene_renderer.cpp`
  (`setInteractivePipelineDeferral`, the refraction phase), `src/app/application.cpp` and `live_profile_run.cpp`.

## Problem

Two procedural pipelines are built the first time a frame needs them: the unlit fast path (ADR-1673) and the
refraction pair plus its depth lay-down (ADR-1603). They were created synchronously, on the main thread, inside that
frame. On a cold Metal shader cache that is the whole Metal compile of the procedural uber-shader: in an
`--open-sequence` run (Hyperspace, then Neon Vector World) the first switch held the main thread for **17.0 s**
(`pipeline-timing render 'procedural-refract' 17023.8 ms`; no frame was drawn in between). The label was wrong too:
every pipeline with a custom fragment entry was called `procedural-refract`, so the stall was the unlit fast path's,
not refraction's. A live set that switches to a scene with an unlit surface or glass for the first time on a machine
froze for a quarter of a minute.

## Decision

- `gpu::startBackgroundRenderPipeline` compiles a pipeline on Dawn's workers with nobody waiting; its result lands in
  shared state the frame loop's event processing fills in.
- `SceneRenderer::setInteractivePipelineDeferral(true)` (the live editor and the live profiler, beside ADR-233's
  interactive environment budget) makes the procedural renderer start those pipelines in the background the first
  time a frame wants them. Until they land, the surfaces draw their defined fallbacks: unlit surfaces take the full
  lit path (ADR-1673: the same colour within one level), and the refraction phase stays off, so refractive surfaces
  draw as their opaque material (the ladder's Low look, ADR-1603).
- Off, which is the default and every offline render, test and headless capture, they are created where first
  needed, exactly as before.
- The pipelines are labelled by what they are (`procedural-unlit`, `procedural-unlit-twosided`).

## Consequences

- Measured after the change (warm cache): the unlit pair lands 170 ms after the switch, in the background
  (`pipeline-timing render (background) 'procedural-unlit' 170.2 ms`), and the switch's 90 frames take 3.2 s as the
  other switches do. A cold-cache run was not repeated: it would have cleared avgen's shader cache on the owner's
  machine (ADR-1560), making their next launch cold.
- On a cold cache the first seconds after a switch show the fallback look; nothing freezes.
- Material-program variants (ADR-1493) already compiled in the background and are unchanged.

## Addendum: imported glass on entities

The deferral covered the procedural surfaces only. The entities' four refraction pipelines (two whole lit shaders and
two depth passes) were still created on the calling thread, in Studio's renderer and in a render job's warm-up renderer:
a rehearsal or a render on a machine that had not built them stopped the window for seconds. They now follow the same
rule. Glass draws opaque until they land; when the lit feature mask grows, the older pipelines draw the glass while the
new ones are built. A render job's own renderer still waits for what it draws with.

## Addendum: glossy reflections

The entities' glossy reflection pipelines follow the same rule: no reflections until they land, and the older pipelines
go on while ones for a grown feature mask are built.

## Addendum: a render builds at its start what it can switch on

A render stepped by the window stopped it for about 2 s each time the lit features seen grew partway through: the wait
for the new compiled material variants, then the glass and reflection pipelines. A render draws a snapshot, so what can
switch on is known before its first frame: the scene, the effect list and the parameter paths its routes, timeline
tracks and cues write (`scene/lit_foreseen.hpp`). Its warm-up now starts the mask with those features and builds the
on-demand pipelines the scene could need. The live window is unchanged, and the mask still grows on first use for what
cannot be read ahead.

A feature counts only if it can show: a disabled effect or light, or a hidden entity, only when a driven path can
enable it, and a material program only if the scene carries it. The reading is coarse in two places: any driven
`/visible` path counts every hidden entity, and an effect whose trigger never fires is still counted.

Known leftovers, still on the calling thread on first need, after start-up:

- A lit feature that could not be read ahead (a sequence that swaps scenes, for one): the variant wait and the glass
  and reflection pipelines, as above.
- The textured lit pipelines (a material program that samples a texture), the portal pipeline, the traced-mode
  resources, a tone-map, debug, composition, output or shader layer pipeline for a new target format or blend mode, the
  temporal effects' own, a new latent particle shape's, and a shader reload.

## Addendum: a rehearsal's takes share what was measured

A rehearsal draws one project once for each take, with a new renderer each time, and each renderer measured its passes
again: a pass with no known cost is drawn in bands, the calling thread waiting on each. That held the window for
300 to 650 ms in every take. The takes of a rehearsal now share one book of pass costs (`SliceBook`), handed from each
renderer to the next. It decides only how a pass is cut, and banded and whole passes are the same picture: the frame
hashes of a rehearsal's takes are equal with and without it.

Still on the calling thread: the first take's measuring (nothing is known yet), and 150 to 200 ms in the first frame of
each later renderer (the sky's lighting maps, synchronous pipeline builds, uploads).

A take may start in front of something dearer than the take before it ended on, so a march, and a pass expected above
40 ms, is measured again once in each take (ADR-3386). The cheaper passes are not.

## Addendum: the measuring is spread over the window's frames

The first take still measured every pass inside one warm-up frame, the window's thread waiting on each band: 640 to
1,050 ms. The warm-up's picture is thrown away, so that frame need not be drawn to its end. A yielding job's warm-up now
stops once it has measured for a set time (`kWarmMeasureMs`), lets the window draw, and draws the same frame again, going
on from the row it had reached (`gpu::MeasureBudget`).

What does not change: the pieces. Each unmeasured pass starts with the same thin band, one piece is waited for before the
next is sent, and what is learned is the same. Everything before that row is drawn again in each frame, never skipped: a
march behind a missing depth would look cheap. A pass begun in an earlier frame lacks its upper rows, so the frame ends
with it and nothing is measured behind it.

When programs or pipelines were still compiling, the warm-up drew stand-ins and left some passes out (a glass's own). It
draws once more when they are ready, and measures the passes it had left out and the dear ones, so that the job's own
frames meet none that nobody measured.

What stays: every step draws the frame's known passes again, so no step is shorter than that. A render that does not yield
(the command line) measures in one go, as before. A portal's other world has its own renderer, which has no budget.
