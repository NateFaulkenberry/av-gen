# ADR-3143: A height image is the terrain's ground, and Houdini makes it

Status: accepted

## Context

A terrain node's `world` block has had `heightImage`, `imageHeight` and `imageBlend` since the world map was written
(ADR-046): `WorldMap::height` blends a painted greyscale image over the noise layers. Nothing ever read the file. The
keys were parsed and saved, the image pointer was never set, and a scene that named an image drew its noise layers
without a word. `document.schema` did not list the keys, so no agent could find them either.

That left Houdini's terrain with one way in, a GLB mesh. A mesh gets none of what the terrain node gives: the ground and
rock materials, `world.generate` ecology, the camera floor (`followClearance`), the height-following fog, the crowd's
walking grid.

## Decision

**A. `world.heightImage` is read, and the whole terrain follows it.**

- **Loaded at scene load**, from the project (the path is resolved by the asset registry, relative to the project folder),
  by `assets::loadHeightImage`, and attached to the node's world map, which is then measured again (the parser measured
  its height range without the image, and altitude, biomes and ecology select on that range).
- **A file that cannot be read refuses the load**, naming the file. A terrain that quietly falls back to its noise is
  the failure this key exists to end.
- **Format.** A 16-bit greyscale PNG is the one Houdini's helper writes: 65,536 steps over the height range is 9 mm over
  600 m, which is finer than the terrain mesh, and a PNG needs nothing but the standard library to write. An EXR is also
  read (its R channel, as float) for a file that must carry heights exactly. An 8-bit PNG or JPEG loads but bands: it is
  accepted, not recommended. At most 8192 x 8192. Values are 0..1 and clamped.
- **Mapping.** The image covers the whole `size`, centred on the node's origin: row 0 is the north edge (-Z), column 0
  the west edge (-X), the first and last pixels on the edges. 0..1 spans `imageHeight` metres above `baseHeight`.
  (The code once flipped rows against its own comment; no scene could have depended on it, since no image ever loaded.)
  `imageBlend` 1 replaces the noise layers; features (rivers, lakes, clearings) are still applied on top.
- **Everything reads the one height function**, so nothing else changed: the terrain meshes, the slope the materials blend
  on, `world.generate` and the biome altitude, `TerrainQuery` (camera `followClearance`, placement, the crowd grid) and the
  height bake the fog follows.
- **Set by `document.patch`**, not a new tool. `document.schema` now types a terrain node's `world` block (`heightImage`,
  `imageHeight`, `imageBlend`, `baseHeight`, `size`, `seaLevel`), with the orientation and the ranges. A dedicated tool
  would add a second way to say the same thing, and the patch already gives undo, validation and save with the scene.
- **`avgen_export_heightfield(node, asset, size=1024, layer="height")`** in the Houdini lane's prelude samples a
  Heightfield SOP's `height` volume on a grid (at most 2048 on the long side), writes `art/out/<asset>.height.png` and
  returns `image`, `resolution`, `size`, `center`, `heightRange`, `baseHeight`, `imageHeight`, `warnings` and `patch`,
  the exact keys for the engine agent. It does not use COPs or an image ROP, so Apprentice, which refuses glTF but allows
  OBJ and image output, is not a question; it ran on this machine's Apprentice licence.
- **Who does what.** The art agent writes the image and reports the `patch`; the engine agent applies it. The art-apps
  skill has the chain ("Terrain from Houdini"), the houdini-authoring skill the helper.

**B. Zone-masked scatter (amends ADR-3123).**

- **`avgen_zone_mask(node, zones, seed=1)`** thins a SOP's points by zones given as numbers in the engine's metres and
  axes: `circle [x, z, r]`, `polygon [[x, z], ...]`, `path [[x, z], ...]` with a `width`, each with optional `feather`
  and `keep`. It adds a Python SOP, keeps the weight in a point attribute `zone`, and returns the node to carry on from.
  `avgen_zone_weight(zones, x, z)` is the same rule for one position. The rule and the SOP share one source text, so
  they cannot disagree.
- **Variants** are not a new node feature. A `variant` point attribute already splits the export into one placements file
  per model, and one scatter node holds one model; the recipe shows three variants with a turn about up and a size per
  copy (`orient`, `pscale`), which `avgen_export_points` already writes.
- **Where the zone numbers come from.** The art agent may call any read-only tool, so `document.get {document: "scene"}`
  gives it each terrain's `world.features` (a `flat` feature's `path` and `width` is a clearing or a road) and each
  node's position and scale. A zone the scene does not hold comes from the request, or in the engine agent's brief.
  No new read tool.

### Rejected

- **A `terrain.set_height_image` tool.** A second path to the same keys.
- **COP or image-ROP export from Houdini.** More licence and sandbox surface than sampling the volume in Python.
- **N variants in one scatter node.** One model per node is the instancing design; it needs engine work for no gain over
  the split the export already does.

## Proof

- **`tests/unit/test_height_image.cpp`** (written first; the five cases failed on the tree before the change: the image
  was never attached, a missing file loaded, the schema had no terrain keys): a 16-bit PNG tilted plane reads to its
  arithmetic through the terrain query, slope, normalised altitude and the fog's height bake, with row 0 at -Z; an EXR
  gives the same heights exactly; a missing or corrupt file refuses the load naming it; a save keeps the keys and reloads
  to the same ground; `document.schema` lists the keys.
- **`tests/rendering/test_terrain_height_image_gpu.cpp`:** the same terrain with and without a 30 m hill image draws
  differently (thousands of pixels, in the part of the frame flat ground never reaches), and the camera floor is the hill.
- **Hidden `[.houdini]` case** (real Houdini, Apprentice): a Heightfield SOP is exported, loaded as a terrain, and the
  heights Houdini's own volume gave at five places come back within a centimetre; points scattered on it are
  masked by a circle, a polygon and a path (none inside), split into three variants with distinct turns and sizes, and
  parsed by the scene's own placement reader.
