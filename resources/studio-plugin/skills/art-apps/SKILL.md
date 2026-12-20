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
- Prefer the application whose source stays editable for the next revision.
- When a request is ambiguous, choose, and say why in one line of your final paragraph. Do not ask which application to use.

## The art/ folder (every application uses it the same way)

```
art/src/<app>/          editable sources, one folder per application (below)
art/materials/<name>/   tileable texture maps not tied to one model (Designer), with their handoff.json
art/work/<asset>/       what one application hands the next: <asset>.obj (or .glb, .fbx), maps/, handoff.json
art/out/<asset>.glb     FINAL: the only model file asset.import takes
art/preview/            small CPU previews: <asset>_<app>.png
```

**Sources and engine-ready files stay apart.** An asset's editable source goes in `art/src/<app>/`, never in `art/out`
or `art/materials`; those hold only what the engine or the next step reads.

| Application | Source in `art/src/<app>/` |
|---|---|
| Blender | `<asset>.blend`, saved by Studio after every `blender.run` that makes an asset, textures packed |
| Houdini | `<asset>.py` (the source of truth) and the scene beside it, `<asset>.hipnc` (`.hiplc`, `.hip`, as the licence writes); Studio keeps both after every `houdini.run` that makes an asset |
| Substance 3D Designer | `<material>.sbs`, an editable graph; for a material from Adobe's bundled library, `<material>.recipe.json` (the library material and its settings; Studio writes it on every `designer.render`), never a copy of the library `.sbsar` |
| Substance 3D Painter | `<asset>.spp` |
| Substance 3D Sampler | `<asset>.ssa`, with its input photos in `<asset>/inputs/` |

Name the asset (`asset` on `blender.run` and `houdini.run`) so its source and its GLB share a name. A `.sbsar` goes into
`art/materials` only when it was cooked from a graph in `art/src` or the person placed it there. Images fetched from the
web stay in `references/web/`: point to them by path, do not copy them into `art/`.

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
   from the model's own materials unless the engine assigns the maps (the next chain). The designer-authoring skill has
   the details.
5. **A tileable surface on the terrain, or on a model without a Blender round trip.** The engine can point a terrain's
   ground and a steep-slope rock at maps in the project (`material.set_textures` on a terrain node, material `ground` or
   `rock`, with `tileMetres` and a rock `slope`), and a model's material at maps the same way. That tool is the engine
   agent's, not yours: render the set into `art/materials/<name>/` (baseColor, ORM, normal; seamless, ground at 2048 or
   less), and say in your answer which set is meant for the ground and which for steep rock, the real-world size of one
   tile in metres, and the normal convention. At most four maps are read across ground and rock together (for example
   ground colour, normal and ORM plus rock colour), so name the four that matter most.

5. **Scatter at scale** (a field of rocks, a forest floor, debris). Houdini makes the copy model and its variants
   (chain 1 for each GLB), scatters points and writes the placements with `avgen_export_points`
   (`art/out/<asset>[_<variant>].points.json`, at most 65,536 per file). Import each variant's GLB; do not bake the
   copies into one model. In your final paragraph, name each GLB with its placements file: the engine agent places
   each pair with `scene.create_node {kind: "scatter"}`, drawn as GPU instances. Placements are positions, rotations
   and sizes, not geometry, so this holds on Apprentice too.

**A Houdini Apprentice licence may not export glTF** (`capabilities.gltfExport` is false, and `avgen_export_glb`
refuses). Always take chain 1 there. Never write geometry out yourself in Python to get around that limit. Apprentice
previews carry a watermark, which is fine for a check image.

Finish with: for each asset, its source file and its engine-ready file (`art/src/blender/rock.blend` and
`art/out/rock.glb`), which applications you used and why, what you imported and under which name, and anything you
could not do.
