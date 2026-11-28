# ADR-2237: a procedural with no enabled deformer draws without the deformer loop

- Status: Accepted (2026-11-27), eng/115-procedural-plain (Parallel Engine Programme, Agent 1; profiling spike
  `~/Desktop/av-gen-review/115-parallel-engine/11-stage-b/01-ui-readiness/03-procedural-profile/REPORT.md`)
- Code: `shaders/procedural.wgsl` (`PROC_DEFORMERS`, `deformRun`), `rendering/procedural_renderer.{hpp,cpp}`
  (the plain twins, `DrawItem::plain`, `setPlainVertexPath`, `ProceduralStats::plainDraws`)
- Tests: `tests/rendering/test_procedural_gpu.cpp` (`[adr2237]`)

## Context

The procedural path cost 10.3x the glTF entity path at matched triangles and materials (the city probe and the
profile lab). The bisect named the hot stage: `deformRun`'s loop. Its body holds every deformer kind, the field
evaluator among them, and it is compiled into the one vertex program every procedural draws with, so a draw with no
deformer pays for the program's registers and size on every vertex of every pass. Removing the loop (spike arm v2)
took the lab from 178.7 to 70.5 ms of GPU and Neon Dreams' Realtime frame from 97.0 to 54.5 ms, with Neon Dreams'
offline frames bit-identical (18 of 18).

## Decision

1. **`override PROC_DEFORMERS: bool = true`** in `procedural.wgsl`. False, `deformRun` returns what the loop computes
   when no slot is enabled, the same expressions in the same order: the point (`fromWorld`), or
   `model * instancePoint(inst, p)`. Nothing else in the vertex stage changes (wind, FX displacement, pulse and living
   chroma stay; spike arm v3 is not this decision).
2. **Plain twins, built at load.** Each pipeline that draws with `vs_proc`/`vs_proc_depth` has a twin with the constant
   false: the lit pair and the depth pipeline (prepass and shadows) beside them in `createPipelines`, the unlit fast
   path's pair beside its own, and the compiled-materials variant's four lit and unlit pipelines (the variant is active
   only when all nine have landed). The slab, refraction and wire pipelines keep the loop. No pipeline is built on a
   frame because a deformer was toggled.
3. **Chosen per draw on the CPU, every frame.** `DrawItem::plain` is "no enabled deformer in this frame's stack"
   (`enabled == 0`, the slab path's test). A disabled slot is packed with code -1 and the loop skips it, so the twin
   draws it the same. Turning a deformer on moves the draw to the general pipeline on that frame, and off moves it back.
   The refraction pass never takes a twin, and a twin that is missing leaves the draw on the general pipeline.
4. `setPlainVertexPath(false)` draws everything through the general program (the comparison arm), and
   `ProceduralStats::plainDraws` counts the draws, in every pass, given a twin.

## Consequences

- The deformer-free procedurals (most of Neon Dreams' city kit) draw with a vertex program without the loop. The gate
  numbers are in the branch's merge note.
- Nine more pipelines compile at load, on a cold cache, all from the module the general ones come from.
- The remaining gap to the glTF path (about 3.8x in the lab) is outside this decision.
