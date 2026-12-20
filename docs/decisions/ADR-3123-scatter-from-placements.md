# ADR-3123: A scatter from a placements file

Status: accepted

## Context

Phase 1 of the Houdini lane could only **realise** copies: Copy to Points with packing off, baked into one GLB. That
only works for tens of copies:

- The glTF loader ignores `EXT_mesh_gpu_instancing`.
- A GLB node is drawn once.

Meanwhile the engine already draws a model many times, as GPU instances with culling and LOD, through a procedural
node:

- a mesh source (ADR-044);
- a `Points` distribution, explicit serialised placements, at most 65,536 (ADR-1118);
- terrain scatter layers and city pieces use the same path.

What was missing was a way for an agent to make such a node from an art application's output without passing thousands
of numbers through a tool call.

## Decision

- **`scene.create_node` gets `kind: "scatter"`**, with `asset` (the imported model) and `points` (a placements file
  `{"points": [[px, py, pz, qx, qy, qz, qw, sx, sy, sz], ...]}`, metres, Y up).
  - **Checks.** The tool reads the file through the session's read policy before anything changes:
    - at most `kMaxBakedPoints` entries and at most 64 MB;
    - ten finite numbers per entry;
    - a non-zero quaternion, which is normalised;
    - no zero scale.
  - **The node.** It writes a procedural node with source `{kind: mesh, asset}`, distribution
    `{kind: points, points}` inline, and `lod.cull` on.
    - A model with several materials is drawn as one object per material over the same placements, by the existing
      part expansion.
  - **The answer** is a few lines: `kind: "scatter"`, `instances`, `parts`, `points`, and the bounds. It never echoes
    the placements.
- **The placements are inline in the scene**, as ADR-1118 decided for Points: the scene is self-contained, diffs, and
  Save As carries it (the model is copied as any asset is). A `pointsFile` reference in the scene was rejected because
  it would need a new key, a new resolve step, a new hash input and a new file for Save As to carry.
- **Houdini's `avgen_export_points(node, asset, variant="variant")`** writes the file from a SOP's points by Copy to
  Points' rules:
  - rotation from `orient`, else `N` (+Z) with `up` (+Y, default world Y), else none;
  - scale from `pscale` × `scale`;
  - an integer or string `variant` attribute splits the points into `<asset>_<value>.points.json`, one per variant
    model;
  - more than 65,536 in a file is refused with "split it".
  - Placements are positions, rotations and sizes, not geometry. The geometry still leaves an Apprentice Houdini only
    as OBJ, so ADR-3092's rule holds.
- **Who does what.** The art agent makes and imports each variant's GLB and reports each one with its placements file.
  The engine agent places them, because placing in the scene is its job.
- **Where the agents are told.** The art-apps skill (chain 5), the houdini-authoring skill (helper and recipe), the
  art-handoff skill (the placement) and the art role.

### Rejected

- **`EXT_mesh_gpu_instancing` in the loader.** At least 1.5 to 2 ew to route glTF instances into instancing.
  - Blender would have to rebuild the instances from Houdini's points anyway, because Apprentice cannot write glTF.
  - The copies would be locked in one file, without per-instance culling, LOD or effectors.
- **An ecology or ecosystem layer.** Those are planned in the engine from biome rules, or are light points: the wrong
  owner for an authored layout.

## Proof

- **`tests/unit/test_scatter_node.cpp`:**
  - a scatter becomes one culled procedural with three placements, and both materials of a two-material model draw all
    three;
  - it saves, reopens and survives Save As, with the model copied;
  - one undo removes it;
  - refused: no file, 65,537 placements, a malformed entry, a zero scale, an empty list, a file outside the readable
    folders, and text that is not JSON.
- **`test_art_lane.cpp`, through the fake `claude`:** Houdini writes 40 placements, Blender makes the GLB, the art agent
  imports it, and the engine agent places the scatter.
- **The Studio E2E** `regress.art-houdini-chain` places 12.
- **Hidden `[.houdini]` cases:**
  - `avgen_export_points` writes Copy to Points' rotation (N = +X is a quarter turn about +Y) and scale, split by
    variant (5,000 points);
  - a real Houdini, Blender and scatter chain places 2,000 stones.

## Amendment (ADR-3143): zones

`avgen_zone_mask(node, zones, seed=1)` thins points by circle, polygon and path zones given as numbers (with `feather`
and `keep`), and the houdini-authoring recipe shows three variants with a turn about up and a size per copy. Variants stay
one scatter node per model. The zone numbers come from `document.get` on the scene (a terrain's `flat` features, node
positions) or from the request.
