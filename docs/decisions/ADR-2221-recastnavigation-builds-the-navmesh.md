# ADR-2221: recastnavigation (Recast + Detour) builds and answers the navigation mesh for authored geometry

- **Status:** Accepted (2026-11-27), on `eng/115-navmesh`.
  - The owner approved recastnavigation v1.6.0 on 2026-11-26 (115 decision C2).
  - The orchestrator's conditions:
    - fetched by the build, pinned by version and hash;
    - only the Recast and Detour targets;
    - not vendored;
    - the zlib licence in the third-party notices.
- **Code:**
  - `cmake/Dependencies.cmake` (CPM, archive SHA-256 `d48ca0121962fa0639502c0f56c4e3ae72f98e55d88727225444f500775c0074`);
  - `cmake/Install.cmake` (licence notice);
  - `docs/dependencies.md`;
  - `src/nav/navmesh.{hpp,cpp}` (`NavGeometry`, `gatherNavGeometry`, `NavMeshSettings`, `NavMesh`, `NavMeshSurface`);
  - the `crowd.surface` block (`src/crowd/crowd_desc.*`);
  - `Composition::installCrowd`;
  - the navmesh edges in the `crowd` debug layer.
- **Tests:**
  - `tests/unit/test_navmesh.cpp`: two levels, 1 vs 8 threads, the cache, the surface, the crowd block;
  - the hidden `[.neon]` case, which times Neon Dreams' real build.

## Context

ADR-2220 left `NavBackend::NavMesh` named and unbuilt. The 115 Stage A spike voxelised Neon Dreams' 3.6 M triangles and found many layers in one place: decks over streets, and roofs. A heightfield grid cannot represent that.

## Decision

1. **The dependency.**
   - recastnavigation v1.6.0, from the release archive, pinned by version and SHA-256, compiled `SYSTEM`.
   - Only `Recast` and `Detour` are linked. The repository's other libraries are configured but, never linked under `EXCLUDE_FROM_ALL`, never built.
   - **32-bit polygon references.** `RECASTNAVIGATION_DT_POLYREF64` was tried first. UBSan found that Detour's tile data then misaligns its 8-byte `dtLink` (`DetourNavMesh.cpp:1004`) on this branch's first instrumented run. The mesh instead sizes `maxTiles` to the tiles actually built, which leaves 22 − tile bits for polygons per tile: about 300 Neon Dreams tiles leave 8,192 polygons per tile.
   - `CMAKE_POLICY_VERSION_MINIMUM 3.5`, because its `cmake_minimum_required(3.1)` predates CMake 4.
   - DetourCrowd is not used: avoidance is AV Gen's ORCA (ADR-2223).
2. **Input.** The world triangles come from the flattened scene through the path tracer's CPU snapshot (`pathtrace::buildSnapshot`, used read-only). That is the one place the engine already turns entities and instanced procedurals into world-space triangles. Skinned meshes are excluded.
3. **Build.**
   - Tiled, at 128 cells of 0.3 m by default.
   - Each tile runs the whole Recast pipeline: rasterise, three filters, compact, erode, distance field, watershed regions, contours, polygons, detail mesh, Detour tile data.
   - Tiles are built on `threads` workers and added in tile order, so any thread count gives the same mesh (tested).
4. **Cache.**
   - The key is a 64-bit word hash of every geometry byte plus the settings.
   - A hit loads the Detour tiles from `~/Library/Caches/avgen/navmesh/<key>.navmesh` and builds nothing. The directory is overridable with `AVGEN_NAV_CACHE`.
   - Writes are atomic (temp file, then rename).
   - The composition also keeps a built mesh across flattens whose key did not change.
5. **Opt in through the crowd block** (`"surface": {"backend": "navmesh", "bounds", "cellSize", "agentRadius", …}`). This needs no new top-level scene key, and so no new schema entry. The `/crowd` block is untyped until B3.
6. **The INavSurface face.**
   - `findPath`: Detour A* plus `findStraightPath`. A partial corridor counts only within tolerance; otherwise the status is unreachable or exhausted.
   - `ground`: `findNearestPoly` at the caller's height, which is the layer hint.
   - `staticObstacles`: the wall segments of the polygons near the point.
   - `lineClear`: a Detour raycast.

## Consequences

- **Neon Dreams' numbers** are in the Stage B report (`11-stage-b/03-crowds/02-b1/`).
- **The crowd on a multi-level mesh is B3.** `CrowdWorld` passes each agent's own height when it asks for the ground, so agents stay on their layer. Paths and obstacles are asked at the surface's single layer hint (the highest surface by default), which is right for one level and wrong for an agent walking under a deck.
- **Bobbing formations** (ADR-2112) are built where they stand at the time of the flatten. Per-formation local meshes are B3.
- **UBSan:** Recast is compiled `SYSTEM` and runs under the nightly UBSan job through these tests. The B1 run outside the lock is in the report.
