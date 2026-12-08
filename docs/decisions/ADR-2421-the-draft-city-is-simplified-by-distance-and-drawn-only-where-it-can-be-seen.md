# ADR-2421: the Draft city is simplified by distance and drawn only where it can be seen

- Status: Accepted (2026-12-08), eng/115-draft-city (115 Draft plan, step 2; `10-draft-diagnosis/PLAN.md`, §2 Step 2)
- Builds on ADR-029 (culling and LOD), ADR-085 (the mesh LOD chain), ADR-108 (the parts of one asset), ADR-1814
  (the chain prefetch), ADR-2200 (the Draft view), ADR-2237 (the plain procedural draw), ADR-2380 (the cloud march in
  Draft).
- Code: `src/rendering/procedural_renderer.{hpp,cpp}` (`draftDeclaration`, `setDraftCity`, the decision in `update`);
  `src/rendering/visibility.{hpp,cpp}` (`draftCityLevel` and the three thresholds); `src/rendering/render_quality.hpp`
  (`QualitySettings::cityDraft`); `src/rendering/scene_renderer.cpp` (`applyDraftCeilings`, the declaration list and the
  state rows); `src/rendering/quality_policy.hpp` (the offline promise).
- Tests: `tests/unit/test_visibility_culling.cpp`, `tests/unit/test_cloud_live_quality.cpp` and
  `tests/rendering/test_draft_view_gpu.cpp` (`[adr2421]`).

## Context

The Draft diagnosis put the procedural city at 28.9 ms of GPU and about 19 ms of CPU in a Neon Dreams frame at
Emergency: 406 nodes, 2,500 draws and 3.7 M triangles of kit. The city spike
(`11-stage-b/01-ui-readiness/12-city-spike/`) measured what could be done:
- merging the nodes that share a source and a material saved nothing measurable (the kit's nodes are mostly one of a
  kind; the sources that repeat are already instanced), and merging by source alone, which draws the wrong materials,
  saved only 2 to 5 ms of CPU;
- replacing every mesh with a 25% version saved 19 ms of GPU at 20 s and 16 ms at 41 s;
- the GPU cull and LOD pass, switched on for the 406 nodes (the culling check, `11-culling-check/`), made 20 s
  slower by 10 ms and helped only where the city was mostly out of view: one cull dispatch and three indirect draws
  per part is its own cost.

So triangles are the cost, and the way to take them off is a choice made once per object on the CPU, with the draw
left direct.

## Decision

1. **`QualitySettings::cityDraft`** (default false), set by Draft's `city` treatment and by nothing else: no tier,
   ceiling, profile or live rung. `QualityPolicy::assertOfflineIsUncompromised` refuses it. `SceneRenderer` hands it to
   the procedural renderer each frame (`setDraftCity`).
2. **`city`** is a heavy feature with a declaration (`ProceduralRenderer::draftDeclaration`): Full or Reduced, Reduced by
   default in Draft. It is in `kDraftFeatureIds`, so a project's `editor.draft` block may set it, and it is a row in the
   Draft state report whenever the scene has procedurals.
3. **Which objects.** A procedural whose source is an imported mesh, with no authored cull or LOD, no effector, no enabled
   deformer, no wind, no effect lane and no generator. Anything that moves its vertices or its records on the GPU is
   left to the path that knows how; so are the scatter layers, which author their own ladders.
4. **Out of view (the camera and the shadows).** The object's whole record set is proved outside the frustum, or
   below half a pixel, with `objectFullyCulled`, and outside every shadow view with `objectFullyCulledForShadows`: the
   same conservative proofs the cull pass's CPU half uses, run for an object that has no cull pass. The draw is
   skipped in the passes the proof covers. Nothing visible is removed.
5. **The level.** From the size of the object's nearest possible record as a fraction of the viewport height
   (`draftCityLevel`): level 1 at 22% or less, level 2 at 5.5% or less. Level 0 is the source. A mesh of fewer than 240
   triangles keeps its source. The levels are the mesh's own LOD chain (ADR-085), so nothing is authored: the source's
   level 1 keeps 35% of its triangles and level 2 about 12%. The nearest record decides, so no instance is drawn coarser
   than its own size would allow. The parts of one asset (ADR-108) take their lead's decision, so a building's parts
   are at one level.
6. **Direct draws.** The chosen mesh replaces the object's own in the ordinary direct draw: no cull dispatch, no
   indirect draw, no readback, the same pipelines, the same bind groups. What changes is the triangle count and the
   number of draws.
7. **Load.** The chains the first Draft frame needs are built on the worker threads at once (ADR-1814's prefetch,
   extended to the Draft city's objects, each mesh once), (the chain memo's bound is left at 256: a Full frame must not depend on it, and a chain it evicted is rebuilt on demand).
8. **Not done.** The plan's static batching of unlike meshes into shared buffers, and the HLOD impostor cards for far
   blocks, are not built. The spike's evidence was that batching saves CPU only, and the level-2 mesh already reduces a
   far block to 12% of its triangles. Each is a piece of work of its own, with the data in `build.py`, and the
   measurements in the gate record say whether either is still wanted.

## Consequences

- A Full or offline frame is unchanged: the md5s of the eight Full sets are identical between main and the branch (the
  gate record, `11-stage-b/01-ui-readiness/15-draft-city/`).
- Draft draws the city at lower detail in the distance. Level 2's silhouette can differ from the source's by a few
  metres on a tall tower; at 5.5% of the screen height that is a few pixels. The Draft badge says so.
- A Draft frame's `draftCityObjects`, `draftCityCulled` and `draftCityLevels` are in `ProceduralStats`.
