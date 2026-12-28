# ADR-3368: Repeating materials made in Blender

- Status: Accepted (2026-12-28)
- Code: `src/ai/art_tiles.{hpp,cpp}` (the helpers, in the Blender prelude), `resources/studio-plugin/skills/tiling-materials`,
  `src/ai/studio_plugin.cpp` (the art agent gets the skill when Blender can run), `src/ai/agent_roles.cpp` (one line of role text),
  `resources/studio-plugin/skills/art-apps` (where the skill fits in the choice).
- Tests: `tests/integration/test_tiling_materials.cpp`.
- Builds on: ADR-2419 (the art lane), ADR-3147 (height maps), ADR-3155 (Studio runs Blender itself).

## Context

Without Substance 3D Designer the art agent had one line of advice for a tiling surface: "Blender shader nodes, baked to maps".
Nothing told it how to make noise that wraps, bake real shapes to a tile, or see that a map is wrong. A trial of rusted steel plates
showed that Blender can do this well, at 134 s and 1.9 GB for 2048 pixels, with 150 lines that every agent would have had to
work out again.

## Decision

1. **Masks in numpy, not in shader nodes.** Noise, scratches, blurs and blends are arrays that wrap by construction (a noise lattice
   with a whole number of cells, a Fourier blur, marks drawn modulo the tile). The script is shorter than a node graph, exact on every
   run, and faster: about 12 s and 0.8 GB at 1024, 41 s and 2.3 GB at 2048, for the worked example on a busy Mac.
2. **Cycles only looks at real geometry:** one emission bake, straight down, of height, occlusion and a number per block, with 16 samples,
   no adaptive sampling, a fixed seed and at most four threads. The objects are repeated on all eight sides for the bake, so whatever
   crosses an edge comes in at the other.
3. **The engine's conventions, once.** `save` writes 8-bit `_baseColor` (sRGB), `_normal` (OpenGL, from the height in metres), `_orm`
   and `_height`, and returns the `heightDepth` and `tileMetres` that `material.set_textures` takes. It also writes a picture of the
   material four tiles wide, since that is where a repeat shows, and keeps the run's script as the source.
4. **The check reads the files back,** also ones made another way. Each sixteenth of an edge is compared with the pixels beside it, so a
   fault in one corner is found, and grain does not hide a slow shift. A thin joint lying exactly on the edge is not a fault.
5. **Sizes 256 to 2048, 1024 by default.** Noise finer than three pixels is left out rather than drawn as shimmer.
6. **A skill of its own,** given only with Blender, so other runs do not pay for its text. Designer stays the first choice where the person
   has it.

## Limits

- The check cannot tell that roughness, metal or height was saved as an sRGB colour: Blender marks every PNG it writes as sRGB, data
  included, and the numbers are plausible either way. A normal map saved so is found by its mean.
- Tiles are square. Only blocks have a shape helper; anything else is modelled and baked.
