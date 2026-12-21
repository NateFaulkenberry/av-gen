---
name: sampler-authoring
description: How to turn a photo or scan of a real surface into a tileable PBR material with Substance 3D Sampler (sampler.image_to_material), and where the maps go. Read before any sampler.* call.
---

# A material from a photo with the sampler tool

Marker: AVGEN-SKILL sampler-authoring

Studio runs Substance 3D Sampler for you, one job at a time, on this Mac with its network closed: nothing of the
photo leaves the machine. You name the photo, the material and the method; Studio does the rest. Use it when the
source is **a photo or scan of a real surface** (a brick wall, bark, a stone floor, fabric). For a procedural or
tileable material from scratch use Designer; for texturing one model use Painter.

## The loop

1. The photo must be in the project: one the person placed (references/ or art/), or one fetched with
   `reference.fetch_image` into `references/web/`. Never copy a web image into `art/`.
2. `sampler.image_to_material` with `image` (its path in the project), `name` (the material's name), `method` (`ai`,
   the default, for most photos; `b2m` for a flat, evenly lit photo) and `size` (2048 by default).
3. Read the result: `maps` by slot, `source` (the recipe), `normal` (how the normal map was read).

## What it writes

| file | holds |
|---|---|
| `art/materials/<name>/<name>_baseColor.png` | colour, sRGB |
| `art/materials/<name>/<name>_orm.png` | R ambient occlusion, G roughness, B metallic |
| `art/materials/<name>/<name>_normal.png` | tangent-space normal, **OpenGL** |
| `art/materials/<name>/<name>_height.png`, `_opacity.png` | when Sampler makes them; the height map gives the surface depth up close, on a model or on the terrain's ground and rock, where it also decides where rock shows through (art-handoff says how deep to call it, and the rock's `cover`) |
| `art/materials/<name>/handoff.json` | which photo and method made the maps |
| `art/src/sampler/<name>.recipe.json` | the source: the photo, method and size; call the tool again with its `arguments` to remake it |

The maps tile: put them on a model or the terrain as the art-apps skill's chains 4 and 5 describe (for a model already
in the scene, hand the paths back for `material.set_textures`).

## Limits

- One Sampler job at a time; never during a show; a show or Stop ends it with nothing half-written kept.
- If the sampler tool is not offered, Sampler is not installed: use Designer (a similar library material) or Blender,
  and say why.
