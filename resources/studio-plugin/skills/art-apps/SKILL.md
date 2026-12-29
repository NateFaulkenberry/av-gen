---
name: art-apps
description: How the art agent chooses between its applications (Blender, Houdini, Substance 3D Designer, Painter and Sampler) and chains them, how maps reach a model already in the scene, and the shared art/ folder layout every application writes into. Read before deciding how to make an asset.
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
| Simulation or effects: smoke, fire, liquid, destruction, volumes | Houdini (CPU solvers only); a cloud, smoke or fog volume (still or playing on the clock) reaches the scene as chain 9, a wall shattering or debris falling (rigid pieces) as chain 11, and a bending shape (cloth, a flag, a growth) as chain 12 | Blender; or say it cannot be brought into the scene yet |
| Converting, fixing or checking a model (OBJ to GLB, decimating, applying transforms) | Blender | Houdini |
| A surface or material: stone, brick, rust, bark, fabric, ground, wear and dirt; a tiling floor or wall texture | Substance 3D Designer (`designer.render`) | Blender: `avgen_tile` (the tiling-materials skill) |
| A surface no library material can make (a specific pattern or layout) | Designer: write your own graph and `designer.cook` it (designer-authoring, "Your own graph"); only after `designer.list_materials` found nothing that fits | Blender: `avgen_tile` (tiling-materials), or shader nodes baked to maps |
| Texturing one specific model: worn, rusty, painted, dirty; wear and dirt that follow its edges and cavities | Substance 3D Painter (`painter.texture` with a smart material, chain 8) | Designer's wear route (chain 7), then Blender (bake AO, mix by hand) |
| A material from a photo or scan of a real surface (a brick wall, bark, a stone floor) | Substance 3D Sampler (`sampler.image_to_material`) | Designer: a similar library material |
| The person supplied a model that already fits the brief | no application: `asset.import` | |
| A model from another project of the person's | no application: `asset.import` by its full path (art-handoff), then as the rows around this one | |
| The person supplied a model that needs a change for the brief: a part added (a horn, antlers), a material, a new clip, FBX to GLB | Blender, on a copy: `art/out/<name>_<variant>.glb`, the person's file left as it is (rigged-models) | |
| A two-legged character that should act: a gesture, a reaction, an emotion, a walk with character, a clip from a motion library on it | Blender, through `character.inspect` and the `performance` tools (character-performance) | the clips the character came with, played by the scene (rigged-models) |

Where a surface comes from, in this order, stopping at the first that fits:

1. **The person's material library** (`designer.list_materials` or `painter.list_materials`, results with `"source":
   "library"`): materials they downloaded from Substance 3D Assets into their own folder. Render it as it is.
2. **A procedural Designer graph** you write and `designer.cook` (designer-authoring: building a layered natural
   surface).
3. **A CC0 texture set** from Poly Haven or ambientCG (`reference.fetch_texture_set`), only when 1 and 2 do not fit (below).
4. **A tile made in Blender** (tiling-materials). When Designer is not offered this comes right after the library: make it
   yourself, and fetch a set only for a natural surface that has to look photographed.

**Fetching a CC0 texture set.** `reference.fetch_texture_set` takes one `.zip` (ambientCG's
`https://ambientcg.com/get?file=<Name>_2K-PNG.zip`) or a Poly Haven set's image files one by one (from `dl.polyhaven.org`:
the `diff`, `nor_gl`, `arm` (or `rough`, `ao`, `metal`) and `disp` files). Only those sites are reachable, a set is at most
200 MB, and you state the licence the site gives (`"CC0"`). Ask for 2K, PNG and the OpenGL normal map. It saves the
images to `references/textures/<name>/` with a note of where they came from, shows the person a card, and answers with
`maps` (`baseColor`, `normal`, `orm`, `height`), `ormFrom` when occlusion, roughness and metalness are still separate files,
and `normal`: AV Gen reads OpenGL normals, so a DirectX one (`NormalDX`, `nor_dx`) comes flagged with `flipGreen`; flip its
green channel in Blender before use. The engine agent puts the maps on with `material.set_textures`; hand it the `height`
map with a `heightDepth` too (a surface with real relief reads with depth up close, on a model's material and on terrain).
Say in your report which site and which set, and keep the licence in what you write.

Tie-breakers:

- Use the fewest applications that reach the result. Do not chain for its own sake.
- Render an existing Substance material before authoring one: author a Designer graph only when no library material
  fits, even with its settings, seed and presets.
- Prefer the application whose source stays editable for the next revision.
- When a request is ambiguous, choose, and say why in one line of your final paragraph. Do not ask which application to use.
- A supplied model close to the brief is a starting point: change a copy of it rather than making a new one or
  settling for the wrong one. A rigged model keeps its skeleton and clips only through the rigged-models
  helpers; a model animated by object keys keeps its clips by exporting with animations on.

## Showing the person what you made or found

The person reviews art by looking at pictures in Create's Results and putting notes on them. So whenever you make or
find something they should judge, put a picture of it there, as well as saying it in words:

| What | How it becomes a card |
|---|---|
| A model or scene in Blender | call `avgen_preview(name, target, turntable)` in the `blender.run` script (art-handoff, "Previews"); `turntable=True` for eight views of one model |
| A Houdini result | call `avgen_preview(node, asset)` in the `houdini.run` script |
| A Substance material | `designer.render` writes `art/preview/<name>_designer.png` itself: the material on a lit plane and each of its maps |
| A web reference | `reference.fetch_image` saves it as a card showing the site it came from; `reference.board` puts 2 to 16 saved references on one picture, for when the look is several images together |
| How a model sits in the scene | `render.capture` |

Make a new preview after each change worth seeing, with a new name, and say in your closing paragraph which pictures to
open.

## The art/ folder (every application uses it the same way)

```
art/src/<app>/          editable sources, one folder per application (below)
art/materials/<name>/   tileable texture maps not tied to one model (Designer, Sampler, Blender), with their handoff.json
art/work/<asset>/       what one application hands the next: <asset>.obj (or .glb, .fbx), maps/, handoff.json
art/out/<asset>.glb     FINAL: the only model file asset.import takes
art/preview/            medium pictures (about 1024 px) the person sees as cards in Create: <asset>_<app>.png
```

**Sources and engine-ready files stay apart.** An asset's editable source goes in `art/src/<app>/`, never in `art/out`
or `art/materials`; those hold only what the engine or the next step reads.

| Application | Source in `art/src/<app>/` |
|---|---|
| Blender | `<asset>.blend`, saved by Studio after every `blender.run` that makes an asset, textures packed; for a repeating material also its script, `<name>.py` |
| Houdini | `<asset>.py` (the source of truth) and the scene beside it, `<asset>.hipnc` (`.hiplc`, `.hip`, as the licence writes); Studio keeps both after every `houdini.run` that makes an asset |
| Substance 3D Designer | `<material>.sbs`, an editable graph; for a material from Adobe's bundled library, `<material>.recipe.json` (the library material and its settings; Studio writes it on every `designer.render` and `designer.blend_maps`), never a copy of the library `.sbsar` |
| Substance 3D Painter | `<asset>.spp`, saved by Studio on every `painter.texture` |
| Substance 3D Sampler | `<material>.recipe.json` (the photo, method and size; Studio writes it on every `sampler.image_to_material`); the photo stays where it is |

Name the asset (`asset` on `blender.run` and `houdini.run`) so its source and its GLB share a name. A `.sbsar` goes into
`art/materials` only when it was cooked from a graph in `art/src` or the person placed it there. Images fetched from the
web stay in `references/web/`: point to them by path, do not copy them into `art/`.

`handoff.json` in `art/work/<asset>/` says what a step produced (`asset`, `step`, `produced`, `units` metres, `upAxis`
Y, `licence`, `notes`). Read it before the next step. Texture maps, when there are any, are named
`<asset>_baseColor.png`, `<asset>_orm.png` (R occlusion, G roughness, B metallic), `<asset>_normal.png` (OpenGL, Y+),
`<asset>_emissive.png` and `<asset>_height.png` (greyscale, white high; the art-handoff skill says how deep to call it).

## Chains

1. **Procedural shape, finished in Blender.** In `houdini.run`, build the network, then `avgen_export_obj(node,
   "<asset>")`, which writes `art/work/<asset>/<asset>.obj` and its handoff. In `blender.run`, import that OBJ
   (`bpy.ops.wm.obj_import`), give it plain uniquely named materials, apply transforms, and export
   `art/out/<asset>.glb` with the handoff conventions. Then `asset.import`.
2. **Procedural shape on a licence that exports glTF.** `avgen_export_glb(node, "<asset>")` writes
   `art/out/<asset>.glb` directly. Check the materials and import it.
3. **Hand-modelled asset.** Blender alone, as the art-handoff skill describes.
4. **A surface on a model.** `designer.render` writes `art/materials/<name>/<name>_baseColor.png`, `_orm.png`,
   `_normal.png` (or, with `asset`, into `art/work/<asset>/maps/`). Then one of two ways:
   - **The model is already in the scene** (imported earlier, or the person's): do not rebuild it. You have no tool
     that changes the scene; hand the map paths back instead. Say, in your final report, which model node and which
     of its materials each set is for, and list the files by slot (`baseColor`, `orm`, `normal`, `emissive`,
     `height`), the normal convention (`opengl`, as Studio writes it), for a tiling material the tiles per UV unit,
     and for a height map its depth in metres (`heightDepth`). Any surface with real relief that is seen up close
     should come with its height map. The orchestrator (or the engine agent) puts them on with
     `material.set_textures`; you never call it.
   - **A new model you are making:** in `blender.run`, build its material from the PNGs, set the UV tiling, and export
     `art/out/<asset>.glb`; then `asset.import`.
   The designer-authoring skill has the details.
5. **A tileable surface on the terrain, or on a model without a Blender round trip.** The engine can point a terrain's
   ground and a steep-slope rock at maps in the project (`material.set_textures` on a terrain node, material `ground` or
   `rock`, with `tileMetres` and a rock `slope`), and a model's material at maps the same way. That tool is the engine
   agent's, not yours: render the set into `art/materials/<name>/` (baseColor, ORM, normal; seamless, ground at 2048 or
   less), and say in your answer which set is meant for the ground and which for steep rock, the real-world size of one
   tile in metres, and the normal convention. At most four maps are read across ground and rock together (for example
   ground colour, normal and ORM plus rock colour), so name the four that matter most. Give each set its height map
   too (`<name>_height.png`; it does not count against the four, but needs that set's colour map) with its depth in
   metres (`heightDepth`): rock then meets ground by height, its high spots first, and the ground reads with depth up
   close. For rock that should show through flat ground, say a rock `cover` (0.3 to 0.5) and, if wanted, a
   `blendSoftness` (art-handoff has the numbers). A patch that must change its outline (a boulder) is still a model.
6. **Scatter at scale** (many copies of a few models across an area). Houdini makes the copy model and its variants
   (chain 1 for each GLB), scatters points and writes the placements with `avgen_export_points`
   (`art/out/<asset>[_<variant>].points.json`, at most 65,536 per file). Import each variant's GLB; do not bake the
   copies into one model. In your final paragraph, name each GLB with its placements file: the engine agent places
   each pair with `scene.create_node {kind: "scatter"}`, drawn as GPU instances. Placements are positions, rotations
   and sizes, not geometry, so this holds on Apprentice too.
7. **Wear that follows one model** (Painter's job when Painter is not offered). `designer.bake_mesh_maps` the model
   (`ambientOcclusion`, `curvature`, and `worldNormal` and `position` for triplanar grunge); `designer.render` a
   generator (`painter:generators/mg_metal_edge_wear`, `mg_dirt`, `mg_dripping_rust`) with those bakes as `inputs` and
   `maps: ["output"]`, at the bake's size, to get a mask; render the clean and the worn material at that same size;
   `designer.blend_maps` them with the mask (`under` clean, `over` worn, `asset` the model). The result goes on the
   model as in chain 4.
8. **Texturing one model in Painter.** `painter.list_materials` for a smart material, then `painter.texture` with the
   model (OBJ, FBX or GLB, with UVs), its `asset` name and the `smartMaterial`. Studio runs Painter itself and writes
   `art/work/<asset>/maps/<asset>_baseColor.png`, `_orm.png`, `_normal.png` and the source `art/src/painter/<asset>.spp`.
   The maps go on the model as in chain 4. Painter writes no height map yet: when the model must read with depth up
   close, say so in your report. The painter-authoring skill has the details.
9. **A volume** (a cloud, smoke, a fog bank). Houdini makes a fog VDB and writes it with `avgen_export_volume`
   (`art/out/<asset>.volume.json` and `.density.f32`). Nothing to import: report the `.volume.json` in your final
   paragraph and the engine agent places it as the fog's density. One volume per scene for now. It may move: a smoke
   or pyro sim exported with a frame range (`frames=(first, last)`) plays on the scene's clock, frame by frame. Apprentice
   writes VDB volumes, so this holds on Apprentice too.
10. **Terrain from Houdini** (hills, valleys, a basin, terraces: ground that is more than the engine's noise). Build the
    heightfield in `houdini.run` (a `heightfield` node, shaped with noise, distortion, terraces and masks, centred on
    the origin, in metres; the erosion nodes do not cook here), then `avgen_export_heightfield(node, "<asset>")`. It writes
    `art/out/<asset>.height.png` (16-bit, row 0 at -Z, column 0 at -X) and returns the image path, `size`, `baseHeight`,
    `imageHeight` and a ready `patch`. You do not change the scene: in your final report, give the engine agent the
    result's `patch` verbatim and say which terrain node it is for. The engine agent applies it with `document.patch`
    to that node's `world` block (`/nodes/<i>/world`: `heightImage`, `imageHeight`, `baseHeight`, `size`, `imageBlend`
    1), after `document.schema {pointer: "/nodes/*/world"}`. Then the engine's own ground, ground and rock materials,
    plants and trees from `world.generate`, the camera floor and the ground-following fog all follow it, and Houdini's
    scatter points, made on the same heightfield, stand on it. Rivers, lakes and clearings the scene already has are
    still applied on top of the image. Say if you could not use Houdini and what you did instead; do not draw ground in
    Python.
11. **Rigid pieces that move** (a wall shattering, debris falling, blocks tumbling). Houdini simulates them (RBD Bullet
   Solver, CPU) and writes them with `avgen_export_pieces` (the pieces OBJ and `art/out/<asset>.motion.json`); Blender's
   `avgen_import_pieces` makes the skinned GLB, a joint per piece and one clip; then `asset.import`. Report the clip's
   name and length and when it should happen: the engine agent cues it once. At most 255 pieces. Bending shapes are
   chain 12. A few rigid parts that simply move (a door swinging, a wheel
   turning, a lever) need none of this: key the objects in Blender and export plain node animation, with no armature, as
   the art-handoff skill says; the engine plays it as a clip and the engine agent cues it the same way. A fracture of
   many pieces stays on the skinned route (one mesh, one draw).
12. **A bending shape** (a flag or sail waving, cloth, a growth, a squash, any mesh that deforms). It reaches the scene
   as morph targets (shape keys) and a clip of their weights. Two ways:
   - **From Houdini:** deform the mesh at fixed topology on CPU nodes (the houdini-authoring skill), then
     `avgen_export_point_cache(node, "<asset>", frames=(first, last), fps=24)`. In `blender.run`,
     `avgen_import_point_cache('art/out/<asset>.pointcache.json', '<asset>', clip="Play", tolerance=None,
     max_keys=48)` compresses the frames to key shapes (linear between neighbouring keys, within `tolerance` metres,
     default 0.2% of the mesh's size), keys them as shape keys and exports `art/out/<asset>.glb`. It returns the keys,
     the largest miss (`error`) and the clip; if the miss shows (a fast or noisy sim), lower `tolerance` or raise
     `max_keys` (at most 256), or cache fewer frames.
   - **In Blender alone:** author shape keys on the mesh (a Basis and one per shape) and animate their values in an
     action on the mesh's shape keys (one action per clip), then `avgen_export_morph("<asset>", obj)`. It exports every
     shape key as a target and every such action as a clip, and checks the file.
   Then `asset.import`. In your final paragraph give the clip's name and length, whether it loops, and the target names
   (a scene can set a target's weight by name). The engine blends at most 8 targets at once and draws the morph in
   every pass; the mesh does not also sway in the scene's wind, so put any wind in the shape itself.

## Trees that move in the wind

Every tree should move in the scene's wind. Decide how when you make it:

| The tree is... | Make | The engine agent sets |
|---|---|---|
| Background or mid-ground, one of many, small on screen | A plain GLB (no armature). Bark and leaves as separate, plainly named materials are fine: the whole model bends as one body. | `motion: {"preset": "tree"}` on its gltf node, or in the scatter's `procedural` block |
| A hero, near the camera or held on screen, where the limbs should move on their own | The same model with a wind skeleton: `avgen_add_wind_rig()` then `avgen_export_wind_tree("<asset>")` (below) | `limbs: {}` on its gltf node |

Never animate a tree with keyframes or a clip: the engine moves it from the wind, so it matches every other tree and
the same frame always renders the same.

**A wind skeleton in Blender** (the prelude defines both helpers):

```python
info = avgen_add_wind_rig()            # every visible mesh; or objects=[...], wood=[...]
path = avgen_export_wind_tree("oak")   # art/out/oak.glb, skinned, no animation
result = info
```

`avgen_add_wind_rig` reads the tree's own structure. The trunk is the tallest connected piece of wood; every other
separate piece of wood is a limb, and the longest (`max_limbs`, default 60) get a chain of `limb_joints` bones (default
2) from where they leave the trunk to their tip; shorter ones ride the trunk. Foliage (every object that is not wood) is
bound piece by piece to the nearest bone, whole, so no leaf card stretches. Wood is any object whose name or material
says bark, wood, trunk, branch or stem (or pass `wood=[...]`). Build trees so this works: branches as separate pieces
(not merged into the trunk), leaves as separate cards or clumps. Bones are named `trunk_<i>` and `limb_<n>_<k>`; keep
those names if you rig by hand (`branch_...` for a smaller limb carried by a limb). The result lists the bones, limbs
and foliage pieces: a tree with `limbs: 0` has its wood in one piece and will only sway at the trunk. Then
`asset.import` the GLB and say in your final paragraph which trees are rigged for `limbs` and which are plain.

**A Houdini Apprentice licence may not export glTF** (`capabilities.gltfExport` is false, and `avgen_export_glb`
refuses). Always take chain 1 there. Never write geometry out yourself in Python to get around that limit. Apprentice
previews carry a watermark, which is fine for a check image.

Finish with: for each asset, its source file and its engine-ready file (`art/src/blender/rock.blend` and
`art/out/rock.glb`), which applications you used and why, what you imported and under which name, and anything you
could not do.
