# ADR-3145: A volume from a file: a grid's starting values in a float32 file

Status: accepted

## Context

The roadmap's Houdini phase 5 asks for Houdini-made clouds, smoke and fog in the engine's volumetrics (127-houdini,
04-vdb-plan.md).

- **What Houdini can write.** An Apprentice Houdini writes `.vdb` natively, without a watermark (probed under the art
  sandbox, 2026-12-20).
- **What the engine can read.** No OpenVDB, so not `.vdb`, and adding OpenVDB is a dependency the owner has to
  approve.
- **What it already has:**
  - a static, authored scalar grid: `initial` starting values with no injection, diffusion or dissipation (ADR-1282);
  - a Grid field that samples it trilinearly (ADR-032);
  - the environment fog's `volumeDensityField`, which multiplies the march's density by any scalar field (ADR-032).
- **What is missing.** Only a way to give a grid hundreds of thousands of starting values without writing them into
  the scene file as JSON.

## Decision

- **`GridField::initialFile`.** A path, as written, to raw little-endian float32: `components()` values a cell, in the
  grid's own storage order (x fastest, then y, then z).
  - **At scene load** the composition resolves the path through its asset registry (the scene's folder) and fills
    `initial` with `loadGridInitialFile`, which refuses with the file named:
    - a missing file;
    - a size that does not match the resolution;
    - a value that is not finite.
  - **What the scene keeps.** It writes `initialFile` and never the values. A grid may not give both `initial` and
    `initialFile`.
  - **No shader changed.** Nothing about the simulation or the march changed either: the grid's values are its
    starting values, so a reset and a seek return to them, as ADR-1282's grids do.
- **Houdini's `avgen_export_volume(node, asset, field, max_resolution)`:**
  - reads a fog VDB's active region plus a one-cell empty border densely (`voxelRangeAsFloat`);
  - averages it down by a whole factor until every axis fits (at most 128, the grid limit);
  - writes `art/out/<asset>.density.f32` and `art/out/<asset>.volume.json`. The JSON holds the resolution, the bounds
    in metres, the peak, and the three blocks that place it: the grid, a Grid field node, and the environment keys.
- **Who places it.** The engine agent, with one `document.patch` (the art-handoff skill), so no new tool.
  - The art agent imports nothing for a volume; it reports the `.volume.json`.
  - The skills say: one volume per scene, static.
- **Save As** carries the file with the project's `art/` folder (ADR-3091), so the relative path still resolves in the
  copy.

### Rejected

- **An OpenVDB reader:** a new dependency (Boost, TBB, Blosc) needing the owner's approval. NanoVDB has no stock
  writer on Apprentice.
- **A new placed-medium kind with a 3D texture:** a texture binding, a dispatch arm in about eight shader functions,
  and a scene representation, about 2.5 ew. Worth it later if volumes need their own colour, self-shadow and several
  at once.

## Consequences

- **One volume per scene.** The fog's density field is one field, and it is global: the scene's other fog is
  multiplied by the volume too, so outside it there is none. Several volumes need a compound field.
- **Lighting.** With volumetric lighting on, a density field keeps its air in the march (ADR-2211), so the volume is
  lit by the march's key light, not the froxel grid.
- **Size.** 128 per axis. All grids share 4M floats, and one 128³ volume is 2M of them.
- **Animated volumes** (a file per frame) are not built.

## Proof

- **`tests/unit/test_grid_initial_file.cpp`:**
  - the values load cell for cell and are sampled as a field samples them;
  - the scene keeps the path, not the values;
  - refused: missing, the wrong size, NaN, and `initial` together with `initialFile`;
  - through a session, the volume survives save, reopen and Save As, with the file carried.
- **`tests/rendering/test_volume_gpu.cpp`:** a 24³ cloud file around the far box, as the fog's density, dims that box,
  while the near box, outside the cloud, comes out clearer than through uniform fog.
- **`tests/integration/test_art_lane.cpp`,** fake `claude`: the fake hython writes a volume, and the engine agent
  patches it in.
- **The Studio E2E** art chain places a volume.
- **The hidden real `[.houdini]` case:** a fog VDB from real Houdini is exported, and the values and their orientation
  read back.

Each test failed before the change.
