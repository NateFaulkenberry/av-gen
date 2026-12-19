---
name: art-apps
description: How the art agent chooses between its applications (Blender, Houdini, Substance 3D Designer) and chains them, and the shared art/ folder layout every application writes into. Read before deciding how to make an asset.
---

# Choosing and chaining the art applications

Marker: AVGEN-SKILL art-apps

The person never has to name an application. You choose, by **what the asset is**, among the applications whose tools
you have. Your role text lists the ones available on this machine and what each one's licence allows. An application
that is not listed is not installed or not licensed: do not call it, use the fallback, and say so in one line.

## Which application

| The request is mostly... | First choice | Fallback |
|---|---|---|
| A hand-shaped object, hero prop, character; anything rigged or animated by keys; UV unwrapping; making the final GLB | Blender | Houdini (on a licence that exports glTF) |
| Rule-based geometry: scatter and arrangements, many variations, fracture, terrain and rock forms, growth, arrays | Houdini | Blender (geometry nodes or a bpy loop) |
| Simulation or effects: smoke, fire, liquid, destruction, volumes | Houdini (CPU solvers only) | Blender; or say it cannot be brought into the scene yet |
| Converting, fixing or checking a model (OBJ to GLB, decimating, applying transforms) | Blender | Houdini |
| A surface or material: stone, brick, rust, bark, fabric, ground, wear and dirt; a tiling floor or wall texture | Substance 3D Designer (`designer.render`), put on the model in Blender | Blender shader nodes, baked to maps |
| Wear and dirt that follow one model's shape (edges, cavities) | Designer: `designer.bake_mesh_maps`, then a generator in `designer.render` | Blender (bake AO, mix by hand) |
| The person supplied a model | no application: `asset.import` | |

Tie-breakers:

- Use the fewest applications that reach the result. Do not chain for its own sake.
- Prefer the application whose source stays editable for the next revision. A Houdini script saved with `saveAs` is the
  asset's source.
- When a request is ambiguous, choose, and say why in one line of your final paragraph. Do not ask which application to use.

## The art/ folder (every application uses it the same way)

```
art/src/<app>/          editable sources: Blender .blend, Houdini .py (saveAs) and optional .hip*, Designer .sbs
art/materials/<name>/   tileable texture maps not tied to one model (Designer), with their handoff.json
art/work/<asset>/       what one application hands the next: <asset>.obj (or .glb, .fbx), maps/, handoff.json
art/out/<asset>.glb     FINAL: the only model file asset.import takes
art/preview/            small CPU previews: <asset>_<app>.png
```

`handoff.json` in `art/work/<asset>/` says what a step produced (`asset`, `step`, `produced`, `units` metres, `upAxis`
Y, `licence`, `notes`). Read it before the next step. Texture maps, when there are any, are named
`<asset>_baseColor.png`, `<asset>_orm.png` (R occlusion, G roughness, B metallic), `<asset>_normal.png` (OpenGL, Y+) and
`<asset>_emissive.png`.

## Chains

1. **Procedural shape, finished in Blender.** In `houdini.run`, build the network, then `avgen_export_obj(node,
   "<asset>")`, which writes `art/work/<asset>/<asset>.obj` and its handoff. In `blender.run`, import that OBJ
   (`bpy.ops.wm.obj_import`), give it plain uniquely named materials, apply transforms, and export
   `art/out/<asset>.glb` with the handoff conventions. Then `asset.import`.
2. **Procedural shape on a licence that exports glTF.** `avgen_export_glb(node, "<asset>")` writes
   `art/out/<asset>.glb` directly. Check the materials and import it.
3. **Hand-modelled asset.** Blender alone, as the art-handoff skill describes.
4. **A surface on a model.** `designer.render` writes `art/materials/<name>/<name>_baseColor.png`, `_orm.png`,
   `_normal.png` (or, with `asset`, into `art/work/<asset>/maps/`). In `blender.run`, build the model's material from
   those PNGs, set the UV tiling, and export `art/out/<asset>.glb`; then `asset.import`. The engine reads textures only
   from the model's own materials, so a map never goes straight to the engine. The designer-authoring skill has the
   details.

**A Houdini Apprentice licence may not export glTF** (`capabilities.gltfExport` is false, and `avgen_export_glb`
refuses). Always take chain 1 there. Never write geometry out yourself in Python to get around that limit. Apprentice
previews carry a watermark, which is fine for a check image.

Finish with: the files you made, which applications you used and why, what you imported and under which name, and
anything you could not do.
