# ADR-2510: The Draft city batches its plain procedurals into shared buffers and draws them in runs

- Status: Accepted (2026-12-12), eng/115-draft-city-renderer
- Code: `src/rendering/procedural_renderer.{hpp,cpp}` (`batchModuleSource`, `Impl::startBatchPipelines`, `batchRange`,
  `batchRecords`, `batchProcVariant`, `batchUpload`, `ProceduralRenderer::drawBatch`), `shaders/procedural_batch.wgsl`,
  `docs/help/reference-command-line.md` (`AVGEN_DRAFT_CITY_BATCH_OFF`)
- Tests: `tests/rendering/test_draft_view_gpu.cpp` (`[adr2510]`), `tests/unit/test_procedural_compile_shape.cpp` (`[adr2510]`)
- Builds on: ADR-2200 (Draft treatments), ADR-2237 (the plain path), ADR-2421 (the Draft city: culling and the LOD chain)

## Decision

When the Draft city treatment is on (`QualitySettings::cityDraft`, ADR-2421: the `city` feature Reduced, live editor
only, refused offline), a procedural the Draft city already draws directly is drawn from a batch instead, if it is
plain (ADR-2237: no deformer), opaque or blended (not Mask), has no refraction, wire, emissive-slot light, chroma,
wind sway or effect lane, is not a point or slab draw, and its chosen mesh is not an impostor.

- Its chosen LOD mesh is GPU-copied once into one shared vertex buffer and one shared index buffer (keyed by the
  source mesh, grown by doubling).
- Its records are copied into a batch record buffer; each record names its object, and each object has a slot
  (its `ObjectUniforms`, written as storage) plus its source matrices.
- Its procedural uniforms are reduced to a variant (time and the per-object matrices zeroed, then deduplicated); the
  city has a handful.
- The batch module is the procedural (or compiled-materials) module with `object` made a private copy the batch entry
  points fill from the slot, `fs_proc_unlit` made callable, and `procedural_batch.wgsl` appended. Because `object`
  then comes from a flat varying, the module turns off `derivative_uniformity`: the slot is constant across a
  primitive, so the derivatives a quad takes stay well defined.
- Draws are sorted by pipeline, material, variant, mesh range and record; neighbouring records on one range are one
  `DrawIndexed` (`firstInstance` = the record base). The shadow views draw the same batched objects with a depth-only
  batch pipeline, so they cast exactly as before. Picking reads the slot's ids, so it is unchanged.
- The pipelines compile in the background; until they are ready the city draws as ADR-2421 left it.

Full view and every offline render never batch (their hashes match main). `AVGEN_DRAFT_CITY_BATCH_OFF` turns it off
for A/B timing.

## Measured against the target

Neon Dreams, Draft, live (`--view draft`, batch off then on, two interleaved repetitions; the machine was loaded):

| arm | GPU p50 | gpu.submit | render.record | frame p50 | frame p95 |
|---|---|---|---|---|---|
| A1 parked, 3600x1914 | 20.9 to 19.9 | 6.3 to 2.4 | 8.9 to 7.6 | 33.3 (vsync) | unchanged |
| A3 playing, 1920x1080 | 32.9 to 31.6 | 4.5 to 2.4 | unchanged | 34.3 to 33.5 | 54 to 41 |

Headless at 1512x804 the depth pass goes from 4.6 to 2.7 ms. Stills at three views are the same picture
(about one pixel in ten thousand differs). The plan's estimate for batching was -4 ms GPU and -12 ms CPU; this is about
-1 ms GPU and -5 ms CPU parked (-2 playing). The camera pass's draw count hardly moves (579 to 578): the city's parts
are almost all distinct meshes, so a run of one mesh is nearly always one object, and what the batch removes is the
per-object bind group and buffer binds, not the draws. Merging different meshes into one draw would need vertex
pulling over packed indices rebuilt as visibility changes; it was not built, because the arms are vsync- or GPU-bound
and the GPU does not pay per draw (below).

## HLOD impostors were not built

The plan's (c) was HLOD cards for far blocks. Measured first, headless at 1512x804 (scene pass, ms):

- Hiding every far (level 2) object saves 0.4 to 5.7 ms; forcing every Draft city object to level 2 halves the
  triangles (1.22 M to 0.58 M at 20 s) and saves 2 ms (0.2 ms at a quarter of the pixels).
- Issuing every batch draw as two (the same triangles and pixels, twice the draws) changes nothing.
- The city drawn with the unlit pipeline, or only into depth and shadows, costs what no city costs:

| view | lit city | unlit city | depth and shadow only | no city |
|---|---|---|---|---|
| 45 s | 31.1 | 13.0 | 12.0 | 12.7 |
| 20 s | 30.7 | 7.6 | 6.6 | 7.6 |

So the Draft city's GPU time is its lit fragment shading, not its geometry or its draws, and cards for far blocks
cannot buy the plan's -15 ms. Distance LOD is ADR-2421's and is unchanged. A cheaper lit path for the Draft city is the
lever; it changes the Draft look and is a separate decision.
