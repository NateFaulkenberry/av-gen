---
name: painter-authoring
description: How to texture one model with Substance 3D Painter's tools: pick a smart material, run painter.texture on an OBJ, FBX or GLB, and get the maps onto the model. Read before any painter.* call.
---

# Texturing a model with the painter tools

Marker: AVGEN-SKILL painter-authoring

Studio runs Substance 3D Painter for you, one job at a time. It opens Painter (a window shows briefly), does every step
itself and closes Painter again. You choose the model and the material; you never write code for Painter, and no tool
takes any. Use it when the request is about **one specific model's surface**: "make the robot rusty", "give the crate
worn paint", "dirty the barrel". For a tiling surface (a floor, a wall, ground) use Designer instead.

## The loop

1. `painter.list_materials` with words from the request (`"rust"`, `"worn paint"`, `"leather"`). Smart materials
   (the default kind) react to the model's shape: edges wear, cavities collect dirt. `kind: "material"` lists plain
   materials, applied as one even fill. The person's own library (a folder they fill with Substance 3D Assets
   downloads; Settings > Claude > Agents > Material library) is listed too, with `"source": "library"` and their folder
   as `group`: `.sbsar` as plain materials, `.spsm` as smart materials. Look there first; a name in both is the
   library's. Studio reads the file where it is and never copies it.
2. `painter.texture` with `mesh` (the model inside the project: OBJ or FBX, or a GLB, which Studio converts with
   Blender first), `asset` (its name), `smartMaterial` or `material` (a name from the list, or `<group>/<name>`) and `size` (2048 by default; 1024
   for small props).
3. Read the result: `maps` (the files by slot), `source` (the `.spp`), `timings`.

The model needs UVs. One call is about 20 s for a simple model at 2048.

## What it writes

| file | holds |
|---|---|
| `art/work/<asset>/maps/<asset>_baseColor.png` | colour, sRGB |
| `art/work/<asset>/maps/<asset>_orm.png` | R ambient occlusion, G roughness, B metallic |
| `art/work/<asset>/maps/<asset>_normal.png` | tangent-space normal, **OpenGL** |
| `art/work/<asset>/maps/<asset>_height.png` | height, greyscale, white high (the same file Designer writes); the result carries `heightNote` instead if the model's texture set has no height |
| `art/work/<asset>/maps/handoff.json` | what made the maps |
| `art/src/painter/<asset>.spp` | the editable Painter project: the source |

The height map is the relief you painted or baked, kept as its own file so a surface can show depth up close; the normal map still carries the light. Whether to hand it on, and its depth in metres, is in the art-handoff skill.

A model with several materials has one texture set each: the files are then `<asset>_<set>_<map>.png` and `maps` is
grouped by set.

## Putting the maps on the model

- **The model is already in the scene:** do not rebuild it. End your report with the map paths by slot, the model node
  and the material each set is for, and `normalConvention: opengl`; the orchestrator puts them on with
  `material.set_textures`. You never call it.
- **A new model you are making:** build its material from the maps in `blender.run` (base colour sRGB, ORM's G to
  Roughness and B to Metallic, the normal through a Normal Map node), export `art/out/<asset>.glb`, `asset.import` it.

## Limits

- One Painter job at a time; never during a show; a show or Stop ends it (nothing half-written is kept). Do not retry a
  run that was cut off.
- If the person's own Painter is open, Studio does not start another: say so.
- "Painter didn't become ready" means it is waiting on a prompt only the person can answer: tell them to open Painter
  once, answer it and close it.
- If the painter tools are not offered, Painter is not installed: use the Designer wear route (art-apps, chain 7) or
  Blender, and say why.
