# ADR-2515: The Draft city shades at ReducedLights over froxel lists written brightest first

- Status: Accepted (2026-12-12, approved by the owner), eng/115-draft-city-lighting
- Code: `shaders/clusters.wgsl` (`ClusterParams::options`, the rank-order sort), `src/rendering/light_data.{hpp,cpp}`
  (`ClusterOrder`, `selectClusterLights`, `assignClusters`), `src/rendering/scene_renderer.{hpp,cpp}`
  (`draftCityLightsOn`, `setDraftCityLights`, `RenderStats::clusterRankOrder`), `src/rendering/procedural_renderer.{hpp,cpp}`
  (`setDraftCityLights`, the tier in `prevInfo.z`, `ProceduralStats::draftCityReducedLights`),
  `docs/help/reference-command-line.md` (`AVGEN_DRAFT_CITY_LIGHTS_OFF`)
- Tests: `tests/unit/test_cluster_light_cap.cpp` (`[adr2515]`), `tests/rendering/test_shadows_gpu.cpp` (`[adr2515]`),
  `tests/rendering/test_draft_view_gpu.cpp` (`[adr2515]`)
- Builds on: ADR-133 (material tiers), ADR-2219 (the froxel's rank), ADR-2421 (the Draft city), ADR-2510 (its batch, and
  the measurements that found the cost)

## Why

ADR-2510 measured where the Draft city's GPU time goes on Neon Dreams: not its geometry or its draws, but its lit
fragment shading, and within that the clustered local lights (about 14 of the city's ~20 ms of scene pass at
1512x804). A plain cap on those lights (the existing ReducedLights tier) bought most of it, but the froxel list is in
light-index order, so a cap of N kept the first N lights in the buffer, whatever their brightness: the band's stage
lost its pink floor wash (15% of the viewport changed). Written in ADR-2219's rank order instead, the same cap keeps
the brightest N and the stage keeps its key colour.

## Decision

Whenever the Draft city is on (`QualitySettings::cityDraft`: Draft's `city` Reduced, live only, refused offline):

- The froxel build writes every list best first: score `peak / max(d^2, floor)` descending, the lower index on a tie
  (`ClusterOrder::Rank`). The survivors of a crowded froxel are ADR-2219's, unchanged; only their order is. Every Full
  and offline frame writes index order, exactly as before (its hashes match main).
- Every Draft city object (the objects ADR-2421 decides on the CPU) shades at least at the ReducedLights tier; a rung
  ADR-155 demotes stays Flat. The tier's local-light budget is the quality's existing `reducedTierLocalLights` (4 at
  Emergency, where the measurements below were taken).

In Draft, every other consumer that reads a froxel list's "first N" (entity material tiers, volumetric inject) also
gets the brightest lights; the owner accepted that with the proposal. `AVGEN_DRAFT_CITY_LIGHTS_OFF` (or
`SceneRenderer::setDraftCityLights(false)`) turns both off for A/B timing.

## Measured

Neon Dreams, Draft, Emergency, the treatment off (`AVGEN_DRAFT_CITY_LIGHTS_OFF`) then on.

Headless at 1512x804, scene pass (ms): 31.3 to 19.2 at 45 s, 30.3 to 18.9 at 20 s; the frame's GPU median 92.2 to 79.3
and 83.0 to 72.2. The cluster build's rank sort costs 0.2 to 0.5 ms more.

Live, two interleaved repetitions:

| arm | GPU p50 | frame p50 | frame p95 | render.record, gpu.submit, engine.update |
|---|---|---|---|---|
| A1 parked, 3600x1914 | 20.5 to 16.1 | 33.3 (vsync) | 35 to 43 (one rep 51, the machine at load 66) | unchanged |
| A3 playing, 1920x1080 | 31.1 to 28.6 | 35.1 to 34.2 | 56 to 41 | update 17.9 to 16.9 |

The proposal's estimate for A1 (GPU 20 to 12 or 13) was high: -4.4 ms live against -12 ms of scene pass headless.
A1 at 3600x1914 is vsync-capped at 33.3 ms with or without it. Stills (band at 45 s and the establishing view at
20 s, off over on) show the stage keeping its pink and the establishing view unchanged; the band loses some warm
secondary wash on the left building.
