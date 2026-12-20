# ADR-3120: A terrain's ground can be drawn from tileable material maps, set by material.set_textures

Status: accepted

## Context

A Substance Designer material is a tileable set of PNG maps (baseColor sRGB, ORM, normal OpenGL) in the project's
`art/materials/<m>/`. ADR-3110 lets a model's material take such maps. The procedural terrain could not: its ground is
generated from the biome palette (`world::terrainMaterialProgram`: a colour ramp, ground-to-rock by slope, mottle, glow),
and its vertices carry (biome axis, slope) rather than UVs. ADR-1642 already gave material programs triplanar image
sampling in world space (`textureTriplanar`, `textureTriplanarNormal`, mip from the world footprint, hex-tile
anti-repetition from ADR-1905, at most 4 texture ops and 8 images), used only by hand-authored programs.

## Decision

- **The same `materialTextures` node key, on terrain nodes.** The sets are named `ground` and `rock`. Each takes
  `baseColor`, `normal`, `orm` (`{"asset": file}`), `normalConvention`, `tileMetres` (one tile's size in metres, default 4),
  `antiTiling` (0..1, default 0.6); `rock` also `slope` [low, high] (default [0.28, 0.5], the range the biome ground uses).
  `uvScale`, `occlusion`, `roughness`, `metallic`, `emissive` and a set name other than ground and rock are refused for a
  terrain, and `tileMetres`, `antiTiling` and `slope` for a model. Undo, save and load, Save As (every `asset` string is
  copied into assets/textures) and the document patch are ADR-3110's and needed nothing new.
- **At the flatten**, a terrain with maps and no authored program gets a generated program (`terrainTexturedMaterialProgram`)
  in place of the biome one: ground triplanar everywhere, crossfaded to rock by the vertex slope; the normal from the normal
  maps (UDN), roughness from ORM G and occlusion from ORM R; a layer without ORM is 0.85 rough and unoccluded, a layer without
  a colour map reads neutral grey. The program's texture paths are resolved in the composition's own copy, because the
  per-frame parameter copy rewrites the scene's copy from it (found by the GPU test: a path resolved only in the scene copy
  drew white from the second frame). A terrain that names an authored program keeps it and is warned; `groundGlow` and
  `groundMottle` do nothing while maps are set (warned).
- **Budget.** At most 4 maps across ground and rock together (the 4 texture-op limit): refused by the loader and by the tool,
  with the count. Images are in ADR-1642's two arrays at the largest image's size (capped 4096), mip chain included: a 2K map
  is about 22 MB, so a 4-map terrain is about 90 MB.
- **Tool.** `material.set_textures` takes a terrain node with `material` ground or rock, plus `tileMetres`, `antiTiling`, `slope`.
  Same checks as ADR-3110 (project paths, 8-bit images, size, didYouMean), dry run, one undo step, live-show Never.
  `scene.get_node` lists a terrain's sets with their maps and tile size; `material.list` shows them in `textureOverrides`.
  The art role stays read-only; the art-apps skill tells it to leave the set in art/materials and say which is ground and
  which is rock.

## Consequences

- "Use the wet cobblestone material on the ground" is two tool calls, with tiling in metres and no Blender hop.
- Triplanar blending and the per-pixel mip choice are ADR-1642's; grazing views blur rather than shimmer, and hardware
  anisotropy does not apply (an explicit mip level is sampled).
- Not done: layering by altitude (the vertex carries slope, not height), more than two layers, a mask for biome-aware
  placement, parallax or displacement, compression (E2), re-reading a re-baked map without a rebuild.
