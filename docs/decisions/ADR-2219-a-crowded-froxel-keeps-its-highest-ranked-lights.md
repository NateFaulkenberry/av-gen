# ADR-2219: A crowded froxel keeps its highest-ranked lights, and the cap is 64

- Status: Accepted (2026-11-28). Programme 115 raster item R1, Agent 2, branch `eng/115-cluster-light-cap`.
  Option C approved by the orchestrator; the cap of 64 (option A) was added by condition 2 after the Neon Dreams
  measurement.
- Amends: ADR-033 (clustered forward) and ADR-114 (cluster occupancy). The 32-light, buffer-order cap goes.
- Code:
  - `kMaxLightsPerCluster`, `kClusterRankFloor`, `clusterRankScore`, `lightPeak`, `selectClusterLights` and
    `assignClusters` (`src/rendering/light_data.{hpp,cpp}`);
  - `cs_build` (`shaders/clusters.wgsl`);
  - the stride constants in `shaders/shadows.wgsl` and `shaders/volume.wgsl`;
  - `ClusterParamsGpu::peaks` (`scene_renderer.cpp`).
- Tests:
  - `tests/unit/test_cluster_light_cap.cpp`;
  - `tests/rendering/test_shadows_gpu.cpp` (`[adr2219]`);
  - `tests/unit/test_lighting_lab.cpp` (the per-light report).
- Lab: Lighting Lab case 8, `examples/labs/lighting/crowded/`.

## Problem

`cs_build` filled each froxel's light list in light-buffer order and stopped at 32. The light a crowded froxel lost
was therefore whichever came latest in the scene file, whatever its brightness. Hybrid RT's H4 report found it; the
measurement is in `115-parallel-engine/11-stage-b/02-volumetrics/03-r1-cluster-cap/OPTIONS-NOTE.md`.

**Lighting Lab, crowded-froxel fixture.** It has three parts:
- 196 four-metre stall lamps;
- a 40-lantern rack;
- the scene's brightest light, last in the buffer.

At a cap of 32, 62 froxels overflow and 1,235 light slots are dropped. The key spot is the light lost in every one of
those froxels, which shows as a block-shaped hole in the brightest pool of light in the frame.

**Neon Dreams.** It has 222 local lights, and its 29 long-reach key lights (80-450 m) sit at buffer positions 80-212.
It overflows at four of the five times measured:

| Time | Busiest froxel (lights) | Froxels over 32 |
|---|---|---|
| 12 s | 74 | 19 |
| 25 s | 64 | 39 |
| 36 s | 49 | 24 |
| 50 s (band stage) | 36 | 684, 22% of the grid |

Every consumer reads a list's leading entries, which is buffer order again:
- the forward shading loop;
- the material tiers' local-light budgets (ADR-133);
- volumetric inject's first N (ADR-2213);
- the Draft Reduced ceiling.

## Decision

1. **The cap is 64.**
   - The cluster buffer grows from 396 KB to 780 KB.
   - Shading costs more only in froxels that were over 32: no light is evaluated that was not reaching the froxel
     before.
   - The cap is matched in four places, held together by a test: `kMaxLightsPerCluster`, `MAX_PER_CLUSTER`,
     `MAX_LIGHTS_PER_CLUSTER` and `VOLUME_MAX_PER_CLUSTER`.
2. **A froxel reached by more lights than the cap keeps the best-ranked ones.**
   - **Rank:** `peak / max(d², 0.01 m²)`. `peak` is the light's brightest channel as the shader sees it (colour ×
     temperature tint × intensity × emitter area, `lightPeak`, the numerator of the influence radius). `d` is the
     distance to the froxel's nearest point, the same clamp the admission test uses.
   - **Ties:** a tie goes to the lower index, so equal lights keep the old buffer-order behaviour.
   - **On the GPU:** `cs_build` keeps a full list and replaces its worst survivor (lowest score, then highest index)
     only on a strictly greater score. Every later candidate has a higher index, so that is exactly the
     (score descending, index ascending) order. The pass then sorts the survivors back into index order.
3. **The survivors are written in ascending index order.**
   - **Byte identity:** a froxel at or under the cap writes exactly the list it always did. So a frame in which no
     froxel exceeds the cap renders byte-identically to before; this is what the md5 regression set relies on.
   - **Consumers:** every consumer's "first N" still reads index order. Which N of a crowded froxel a reduced tier
     evaluates is not changed here. That is the B2 aggregation work, which shares this ranking.
4. **Stateless.**
   - The ranking is a pure function of the frame's own inputs: no history, no hysteresis.
   - A seek and a play to the same frame build the same lists; a GPU test plays a camera move and compares the lists
     with a fresh renderer's.
   - If popping at the rank boundary ever needs smoothing, it will be a stateless fade weighted by rank margin, never
     frame-to-frame state. This is the seek≠play bug class R3 found in GTAO.
5. **Spot cones are not in the estimate.**
   - A wide spot that misses the froxel's cone can still win a slot from a light that reaches it.
   - A cone factor is one more `vec4` per light, and it is the next step if a scene shows the problem.

## Consequences

**What changes in existing scenes:**
- Neon Dreams changes by design wherever it overflowed. Lights that were silently dropped now render, most visibly at
  the band stage. The owner sees before/after stills at 12, 25 and 50 s before merge.
- Scenes whose froxels never exceed 32 are byte-identical.

**Cost:**
- The cluster uniform grows by 1 KB, the `peaks` array.
- The build pass does extra work only in overflowed froxels: one 64-slot scan per replacement, then one 64-entry
  insertion sort.
- `lightAssignments` (the per-light report) now reads the ranked selection, so `crowdedOut` means "ranked below the
  cap" rather than "late in the buffer".

**Float agreement:** the CPU reference and the GPU compute the score with the same expression in f32. A near-tie
between two lights can still round differently. The GPU comparison test therefore uses a fixture whose ranking has no
near-ties: one position and distinct peaks.

## Rejected

- **A raised cap alone.** It keeps the arbitrary drop order, and the 12 s peak (74) still overflows.
- **Sorting the whole light buffer by importance.** It changes the summation order of every frame of every scene, so
  nothing stays byte-identical.
- **A finer grid.** About 5× the memory and build cost. It does nothing for a packed rack, or for a 450 m light that
  takes a slot in every froxel at any resolution.
- **Aggregating the overflow into one pseudo-light per froxel.** Not rejected but deferred: it is B2's mechanism for
  the volumetric tier subsets, and it will be built once for both.
