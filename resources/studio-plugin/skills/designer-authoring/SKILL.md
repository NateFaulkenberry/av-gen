---
name: designer-authoring
description: How to make texture maps with Substance 3D Designer's tools: find a material, read its settings, render tileable PBR maps into art/materials, bake mesh maps, wear that follows a model (bake, generator, blend_maps), and get the maps onto a model. Read before any designer.* call.
---

# Substance materials with the designer tools

Marker: AVGEN-SKILL designer-authoring

Studio runs Substance 3D Designer's command-line renderer for you, with no window, on the CPU, in the art sandbox. It turns
a Substance material (`.sbsar`: a procedural graph with settings) into texture maps. Use it when the request is about a
**surface**: stone, brick, rust, bark, fabric, wet cobbles, painted metal, worn plastic, a tiling floor or wall. Use Blender
for shapes and for putting maps on a model; Designer never makes geometry.

## The loop

1. `designer.list_materials` with a few words (`"query": "cobble"`, `"rust metal"`) or a group (`materials`,
   `procedurals`, `generators`). Substance 3D Painter installs a few hundred materials Studio can use in place; their
   references start with `painter:`. The project's own compiled materials are listed too.
2. `designer.info` on the one you picked. It lists each graph's **settings by identifier and type**, its image inputs,
   its presets and the maps it makes. **Never guess a setting name**: a name the material does not have is refused, with
   the valid names in the error.
3. `designer.render` with `name` (what to call the result), and any of `preset`, `params`, `seed`, `size`.
   - `params` take the identifiers from `designer.info`: FLOAT1 a number, FLOAT3 `[r, g, b]` in 0..1, INTEGER1 a whole
     number, STRING text. There are no ranges in the report: most amounts are 0..1; colours are linear 0..1.
   - A preset first, then `params` on top of it, is the quickest way to a look.
   - `seed` gives a different variation of the same material.
   - `size` is a power of two: 1024 for props and quick looks (about 15 s), 2048 for hero surfaces (about a minute).
     Start at 512 or 1024 while choosing, then render the final once.
4. Look at the result before going on: the base colour map is a plain PNG you can read.

## Where the maps go and what they are called

Tileable (not tied to one model): `art/materials/<name>/`. For one model: pass `asset` and they go to
`art/work/<asset>/maps/`. Each file starts with `name`:

| file | holds |
|---|---|
| `<name>_baseColor.png` | colour, sRGB |
| `<name>_orm.png` | R ambient occlusion, G roughness, B metallic (glTF's packed map) |
| `<name>_normal.png` | tangent-space normal, **OpenGL** (glTF's and AV Gen's convention) |
| `<name>_height.png` | height, for displacement in Blender; AV Gen does not read it on a mesh |
| `<name>_emissive.png`, `<name>_opacity.png` | when the material makes them |
| `handoff.json` | which material, graph, settings and seed made these maps |

The source is `art/src/designer/<name>.recipe.json`, which Studio writes on every render: the library material and the
exact arguments of the call (`arguments`). To remake the maps, or to vary them, call `designer.render` with those
arguments (change `seed`, `params` or `size` for a variation, and `name` to keep both). Never copy the library `.sbsar`
into the project; a material the project owns is an `.sbs` in `art/src/designer/`, compiled with `designer.cook`.

Substance materials write DirectX normal maps; Studio turns them to OpenGL and says how it decided in the result's
`normal`. If a surface looks lit from below, render again with `normalFormat: "opengl"`.

## Putting the maps on a model

**A model already in the scene** (imported earlier, or the person's): do not rebuild it in Blender. You cannot change
the scene yourself; the orchestrator (or the engine agent) puts the maps on with `material.set_textures`. Hand them
over in your final report: the model node and the material name each set is for, the files by slot (`baseColor`,
`orm`, `normal`, `emissive`; 8-bit PNGs, as Studio writes them), `normalConvention: opengl`, and for a tiling material
the tiles per UV unit (`uvScale`, e.g. 4 for a 2 m tile on an 8 m floor).

**A new model you are making:** the maps go on it **in Blender**, then the GLB is exported and imported as usual (see
the art-handoff skill):

- In `blender.run`, load the PNGs from the project's `art/` folder, build a Principled BSDF with base colour (sRGB), a
  Separate Color on the ORM map (G to Roughness, B to Metallic; the glTF exporter writes occlusion from a glTF Material
  Output's Occlusion socket, or skip it), and the normal map through a Normal Map node (non-colour).
- For a tiling surface, scale the UVs (or a Mapping node) so a tile is a sensible size in metres, e.g. one tile per
  2 m of floor.
- Export the GLB to `art/out/` and `asset.import` it.

## Baking for a model

`designer.bake_mesh_maps` bakes from a model in the project (GLB, FBX or OBJ with UVs) into
`art/work/<asset>/maps/<asset>_<map>.png`: `ambientOcclusion` (written `_ao`), `curvature`, `thickness`, and
`worldNormal` and `position`, which generators use for triplanar grunge. `size` is the maps' width in pixels. Pass
`high` to bake AO, curvature or thickness from a detailed version onto a simple one.

## Wear that follows the model (when Painter is not offered)

1. `designer.bake_mesh_maps` with `maps: ["ambientOcclusion", "curvature", "worldNormal", "position"]` and a `size`.
2. `designer.render` a generator with the bakes as `inputs` and `maps: ["output"]`, at the same `size` and with the
   model's `asset`: `painter:generators/mg_metal_edge_wear` (edges), `mg_dirt` (cavities), `mg_dripping_rust`.
   Its inputs are named `ambient_occlusion`, `curvature`, `world_space_normals`, `position`; `designer.info` lists its
   settings (`Wear_Level`, `dirt_level`, ...). The result's `maps.output` is the mask.
3. `designer.render` the clean material and the worn one at the same `size` (for example `metal_polished` and
   `metal_rust`).
4. `designer.blend_maps` with `under` the clean set's `maps`, `over` the worn set's, `mask` the generator's output,
   and `asset`: the clean surface where the mask is black, the worn one where it is white. `strength` (0..1) and
   `invert` adjust it. Every map must be the mask's size. It writes `<name>_<map>.png` and the recipe
   `art/src/designer/<name>.recipe.json`.
5. Put the result on the model as above.

## Your own graph

`designer.cook` compiles an editable Designer graph (`.sbs`, written under `art/src/designer/`) into a material in
`art/materials/<graph>/`. Then `designer.info` and `designer.render` take it like any other.

## Limits

- One Designer run at a time; a run is cut off when a show starts and when the person presses Stop: do not retry a
  run that was cut off, say so.
- No GPU, no network, nothing outside the project. Sizes up to 4096.
- If the designer tools are not offered, Designer is not installed: use Blender materials and say why.
