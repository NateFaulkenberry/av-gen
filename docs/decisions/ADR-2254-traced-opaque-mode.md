# ADR-2254: traced-opaque mode -- a traced frame takes the place of the raster's opaque surfaces

- Status: Accepted (2026-11-27), eng/hybrid-rt (Hybrid RT H3.2; STAGE-A-PLAN §13.2, C10 revised)
- Code: `rendering/traced_frame.hpp`, `rendering/scene_renderer_traced.cpp`, `rendering/scene_renderer.{hpp,cpp}`
  (the `traced` branches in `render`), `shaders/traced_inject.wgsl`, `app/render_job.cpp`
- Tests: `tests/rendering/test_traced_opaque_gpu.cpp` (`[traced]`)

## Context

AUDIT.md §5.3 proposed separate premultiplied raster layers merged by a CPU compositor. Reading `SceneRenderer`
gave a smaller design: let the raster's own composite order do the compositing. Every stage after the opaque pass
already composites against two things, the HDR target and the depth; fill those from the trace and the stages run
unchanged. Agent 2 (volumetrics, cf1f66f63) confirmed that the froxel build and the volume composite read only the
frame uniforms, the lights, clusters and shadow views, and the HARDWARE depth with `invViewProj`.

## Decision

1. **`TracedFrame`.** Plain CPU data the size of the HDR target: radiance (before fog) and view depth (<= 0 a miss),
   world normal and roughness, first-hit emission, packed ids. Built by the hybrid job (ADR-2256).
2. **One-shot.** `SceneRenderer::setTracedFrame` gives the next `render` a traced frame; `render` takes it at its
   first line, so no early return can leave it for a later frame. With none, every branch is the frame it always was
   (the md5 gate; a GPU test also hashes a renderer that was given one and had it withdrawn).
3. **`traced_inject.wgsl`.**
   - `fs_traced_depth`, in the depth prepass, replaces the opaque entity, procedural and SDF depth draws. It writes
     the hardware depth `1 + B - A / v` from the frame's own `depthRange`, the exact inverse of `linearViewDepth`, so
     the depth unprojects through `invViewProj` to the traced view depth (tested on the CPU against the projection
     and on the GPU through the linear-depth target). A miss is discarded and stays at 1.0. A surface outside the
     near and far planes is discarded, as the raster clips it.
   - `fs_traced_color`, in the scene pass, replaces the opaque draws, the procedural draw, the meshed SDFs and the
     SDF raymarch. It writes the five scene targets: the colour through the raster's own `applyFog` at the position
     rebuilt from the view depth along the camera's ray (condition 4: one fog law, the same function); the normal,
     roughness and flags; the camera's velocity at that point; the emission with bloom weight 1, as the raster's
     objects carry; the ids.
4. **What still runs, unchanged and in its own order:** the shadow maps from raster geometry, the sky, the
   atmospheric layer, the portal view, the water, the blended entities, the refraction phase, the wire, the grid,
   particles, ribbons, mesh wire, shells, the Environment seam, the particles over clouds, the volume composite,
   distortion, the post layers, the temporal effects and the built-in post chain.
5. **Skipped as well:** the glossy SSR's re-draw of opaque surfaces (the trace's reflections are the reflections),
   and the prepass normals for GTAO (it falls back to normals from the traced depth, ADR-1813).
6. **Velocity is the camera's.** The trace has no previous frame in a one-engine job, so a moving object's motion
   blur is the camera's reprojection of it. Recorded as a limitation.

## The shadow-set mismatch (binding condition 1)

Shadow maps still come from raster geometry, so where the traced surfaces and the raster's shadow-casting set differ,
a raster-lit layer (water, glass, particles, volumetric shadows) is shadowed by something the trace does not show, or
not shadowed by something it does. Every such case, named:

| Case | Trace | Shadow pass |
|---|---|---|
| Alpha-blended glass | passed through (ADR-2252) | casts, dithered by opacity |
| Program-driven visibility (opacity cuts, fades) | the program's cutout per hit (masks only) | the depth pass's discard / dither |
| Alpha masks | cut at the cutoff | cut with the raster's distance fade |
| Generators | absent | cast (GPU records) |
| LOD rungs | rung 0 always | the shadow view's own rung |
| Culled from shadow views (`castsShadow` false, the caster floor) | traced, and its traced shadow is cast | not cast |
| Water | passed through | not a caster |
| Deformers and effectors | at rest | deformed |
| One-sided back faces | camera rays pass; shadow and bounce rays see both faces (ADR-2249) | the depth-only pipeline culls nothing, so both faces cast: the two agree here, listed because the camera's view of such a surface is not the shadow pass's |
| Raymarched SDFs | absent | cast |
