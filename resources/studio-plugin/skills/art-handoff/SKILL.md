---
name: art-handoff
description: The conventions for handing a 3D asset from the art agent to the engine: Y-up GLB, one root node, plain unique material names, emissive materials, small CPU previews. Read before making or importing a model.
---

# The art handoff

Marker: AVGEN-SKILL art-handoff

The art agent makes a model in headless Blender and hands it over as a GLB; the engine agent places it. The engine loads
the file with no conversion, so the file must already be right. These conventions match what the importer does
(`asset.import` loads the model before it succeeds and reports `import.warnings`; **an export is right when
`warnings` is empty and the counts are what you made**).

## Files you can read

Read files inside the project folder only. The person's attachments are in `references/`; an archive they attached is
already unpacked into `references/<archive name>/`. You write only through Blender into `art/`.

**A model in another project** is reached with the asset tools, not with Read or Blender. When the brief names a folder
the person lets the assistant read, `asset.list_importable` with `folder` finds the model, `asset.inspect` and
`asset.preview` show it, and `asset.import` with its full path copies it, buffers and textures included, into
`assets/models/`. Do that first; then open the copy in Blender by its path in this project. Only glTF and GLB models come
in this way: for an FBX, OBJ or .blend, ask the person to attach the file in Create.

## The file

- A `.glb` into `art/out/<name>.glb` (the Blender prelude defines `AVGEN_OUT`). Studio keeps the scene as the asset's
  editable source, `art/src/blender/<name>.blend`, after every `blender.run` that makes an asset (pass `asset`, or the
  GLB names it). Never put sources in `art/out`.
- **Each `blender.run` has 10 minutes; ask for up to 30 with `timeoutSeconds`.** Split very long work (rigging, baking,
  many objects, imported simulations) over several runs, each opening the `.blend` the last one saved (`blendFile`). An
  error names your script's line; fix that line.
- **Y-up, right-handed, metres, scale 1.0.** The loader applies no axis or unit conversion. Blender's glTF exporter does
  this with its default `+Y Up`. A 2 m tall figure is 2 units tall.
- **One root node per GLB.** The asset is placed as one scene node (`position`, `rotationDegrees`, uniform `scale`), so
  parent every part under a single root and apply object transforms. Several unrelated models are several GLBs.
- Triangles only, with normals pointing out and one UV set. A single-sided mesh wound inside out shows only its inside: recalculate
  normals outside, or make the material double sided. No Draco, no GPU instancing, no unlit extension (a file that requires
  one does not load). PNG or JPEG textures only.
- Skinned characters: one skin, at most 256 joints, at most four weights per vertex, animation on the armature. Shape keys
  are dropped.
- **A part that moves rigidly** (a door swinging, a wheel turning, a lever, a piece sliding) is exported as plain node
  animation: no armature and no skin. Keep each moving part its own object (parented to what carries it),
  key its location, rotation or scale, and export with animations on (every action, not only the active one). The engine
  plays each such action as a clip on the model, with a child riding its parent. At most 256 moving mesh objects in one
  file; join parts that always move together. A file may have both node clips and a skin.
- **Editing a supplied rig** (a horn on a horse, a new material, more clips, an FBX to convert): work on a copy and
  export it under a new name, `art/out/<name>_<variant>.glb`; the person's file stays in `references/`. Do not apply
  transforms or the armature modifier on a rigged model: the rigged-models skill has the helpers that import every
  clip, skin a new part to a bone and export the armature with all its clips.

## Names are addresses

The engine agent finds a part by name, so names must be stable.

- **Node names** become entity names (`import.entityNames`). **Material names** are kept on every entity
  (`import.materialNames`). Give every material a plain, unique name (`hull_metal`, `window_glass`). Renaming breaks the
  references to it. Unnamed materials become `material<index>`: avoid that.
- **Emissive parts.** The engine does not read a name to decide what glows. Emission comes from the material:
  `emissiveFactor` must be **non-zero** (glTF's default is zero, and a zero factor emits nothing whatever the texture
  holds; Blender writes (1, 1, 1) with an emission texture) and `KHR_materials_emissive_strength` carries values above 1.
  By Studio's convention, name a glowing material for what it is with the suffix `_emit` (`lamp_emit`, `eyes_emit`), keep
  one emitter per material so it can be tuned alone, and say which materials glow in your closing paragraph. The engine
  agent can then find them in `import.materialNames` and tune them with `material.list` and the node's `emissiveBoost`.
  Give all of one material's textures the same UV set and sampler.

## Height maps: depth on a surface

The engine draws a material's height map with depth up close: grooves hide behind ridges as the camera moves, and a low
sun leaves them in shadow. It reads as depth, but the model's outline stays the mesh's own.

- **The file.** A greyscale 8-bit PNG, white high and black low, on the same UVs as the material's other maps:
  `<asset>_height.png` beside the other maps (or `<material>_height.png` in `art/materials/<material>/`). Designer,
  Sampler and Painter write one. glTF has no slot for it, so it is never inside the GLB: it stays a file.
- **When it is worth it.** Hand on a height map when the surface has relief a viewer can get close to: bark, rock, bricks,
  cobbles, scales, worn or hammered metal. Skip it for smooth or flat-painted surfaces, props seen only from far away,
  and cut-outs; the normal map already covers them.
- **The depth.** Say how many metres the black sits below the white: the real depth of the grooves, whatever the
  tiling: fine grain about 0.01 to 0.03, medium relief 0.02 to 0.06, coarse relief 0.03 to 0.12. Judge it from the
  references and the scale of the surface. At most 0.5. The engine agent passes it as `heightDepth` with the `height` map in `material.set_textures`.
- **Keep the normal map.** The height map moves the surface; the normal map still carries the light across it.
- **Only opaque materials.** A cut-out (leaf cards, grass) or see-through material is drawn flat with its normal map.
- **On the terrain.** The ground and rock sets take a height map too, with its own depth (chosen the same way). It does two things there: rock meets ground by height (rock's high spots show
  first, the ground fills the hollows, instead of a soft crossfade on the slope), and the ground is drawn with depth up
  close. A set's height map needs its colour map (it rides in it), and does not count against the four-map limit. For
  rock that should show through flat ground, also say a rock `cover` (0.3 to 0.5; 0 keeps rock to the slopes) and, if the
  edge should be crisper or softer than default, a `blendSoftness` (0.05 crisp to 0.3 soft; default 0.15). The rock's
  height map should be white on the stones' tops and dark between them; the ground's should be lumpy, not flat.
- **Outlines are the mesh's job.** When the silhouette itself must change (a boulder's lumpy edge, a root flare), give
  the mesh that shape in Blender (subdivide, then a Displace modifier with the height map, applied before export) and
  keep the triangle count sensible; hand the engine the height map for the detail finer than the mesh.

## Blender scripting pitfalls

Errors a `blender.run` script often hits. Call `avgen_help()` to list the prelude's helpers; `inspect.getsource(helper)`
shows how one works.

- **A second UV map in a Cycles material can crash Blender.** A material that reads another UV map through a
  UV Map node can crash it while rendering or baking (a crash, not a Python error), also on a mesh without that map.
  Store the same data as two `FLOAT` attributes on the `CORNER` domain instead, and read them with Attribute nodes.
- **bmesh:** call `bm.verts.ensure_lookup_table()` (and `edges`, `faces`) before indexing them, and again after adding or
  removing elements.
- **`result` must be JSON-serialisable:** turn a Vector, Color, Matrix or Euler into a list (`list(v)`, `[list(r) for r in m]`).
- **"StructRNA of type X has been removed":** do not keep a Python reference to an object, mesh or bone across an
  operator that deletes, joins, replaces or re-enters edit mode. Look it up again by name afterwards.
- **Operators need the right context:** the right mode (`bpy.ops.object.mode_set`), the object active and selected
  (select only what the operator should act on), and a mesh where one is expected. Prefer the data API when it can do the job.
- **Call `bpy.context.view_layer.update()`** before reading `matrix_world` or other computed values after changing a
  transform, a parent or a modifier.

## Water

Do not model water for the engine to show as water, and do not texture a plane to look like it. Model the **ground**
that holds it: a hollow for the pond, a trough for the stream bed, banks that rise on either side, with a bed material
(mud, gravel, sand) that is right when seen through a few centimetres of clear water. The engine agent lays the water
over the hollow with `scene.create_water`: ripples, reflections and a soft shoreline come from the engine, not from the
mesh. Hand over, in your closing paragraph, where the hollow is and how deep it is: the world position of the lowest
point of the bed, the height of the lowest bank, and the outline of the pool or the centreline and width of the stream,
in metres, so the water can be set between them. Keep the bed lower than the banks everywhere inside that outline,
and leave the banks without a hard rim at the waterline. For a stream, say which end is upstream and give the bed's
height along it: the water flows downhill, faster on steeper and narrower reaches. Rocks that stand up through the
water get foam round them and a trail behind; a step in the bed (a ledge, a drop of a few tens of centimetres to a
metre) becomes a small falls, so model it where you want one and say where it is and how far it drops. Only when the person supplies a model that already has a lake
sheet in it, give that material a plain name (`lake_water`): the engine agent can mark that material as water on its node.

## Previews

Throwaway files (bakes, test renders, trial maps) go in `AVGEN_SCRATCH` (`art/work/_scratch/`): Studio removes it when the run ends, along with any new folder in `art/work` named `trial*`, `scratch*`, `tmp*` or `temp*`. Put anything a later step needs in the asset's `maps` folder, `art/out`, or `art/src`, never there.

Every PNG you write into `AVGEN_PREVIEW` (`art/preview/`) becomes a card in Create's Results that the person can open
and put notes on. Whenever you want them to see something, make a preview: do not describe it in words alone.

In a `blender.run` script call `avgen_preview(name, target=None, turntable=False, size=1024)`. It saves
`art/preview/<name>.png` with Blender's Workbench engine (no lights to set up) and returns the path:

- `avgen_preview("hull")` is the whole scene from the scene's camera, or from a camera it frames on everything when the
  scene has none;
- `avgen_preview("hull", target=obj)` frames one object (or a list of them);
- `avgen_preview("hull_turn", target=obj, turntable=True)` is one sheet of eight views around it (each at most 640 px), for checking a model
  from every side.

Call it after the model is built and again after a change worth seeing, with a new name each time so the person can
compare. It puts the scene's engine, camera and size back, so the rest of your script is unaffected.

Otherwise Studio's prelude sets Cycles on the CPU, at most 32 samples and 1280 pixels on the long side, and re-applies that
after any file load. Do not raise the size and do not switch your own renders to the GPU or EEVEE: the GPU belongs to the
show. Keep each Blender run well under two minutes, and do not retry a run that was cut off by a show starting: say so.

## The handoff

1. Art agent: export the GLB to `art/out/`, render a preview, then `asset.import` it (the change the person sees and can
   undo). Read `import.warnings`, `import.bounds`, the counts, `entityNames` and `materialNames`.
2. Reply with: the file, the imported asset id, the bounds in metres, which materials glow, any height map with its
   depth in metres and the material it is for, and any warning.
3. Engine agent: `scene.create_node` with that asset id, check the reported `bounds`, then `render.capture` to look.
   When the art agent hands over a placements file (`art/out/<asset>.points.json`) with the model, place it as one
   scatter instead: `scene.create_node {name, kind: "scatter", asset: <the id>, points: <the file>}`. The model is
   drawn once per placement as GPU instances (at most 65,536 per scatter; the placements are in metres in the node's
   space, so leave its transform at the origin unless the whole field should move). Check `instances` in the answer.
   When the art agent hands over a volume (`art/out/<asset>.volume.json`), read it: its `grid`, `field` and
   `environment` blocks place it. One `document.patch` on the scene: add the `grid` to `/grids` (create the array if
   there is none), add the `field` to `/nodes`, and set the `environment` keys (`volumeDensityField`, `volumeDensity`,
   `fogHeightFalloff`; keep the scene's own fog colour and scattering, or set them for the look). The density is the
   file's values times `volumeDensity`; outside the volume it is zero, so the scene's other fog goes with it. Then
   `render.capture` to look. An animated volume (its `grid` has `framesFile`, `frameCount` and `frameRate`) is placed
   the same way and plays on the scene's clock: frame 0 shows at `frameStart` seconds (0 unless you set it; set it to
   start the puff on a beat), then the frames follow at `frameRate`, blended, holding the last one (or `"loop": true`).
   A seek or a render of any range shows the same frame as a play. Capture at two times to see it move.
   A volume has two ways in, and the choice is about the air. Set `environment.volumeDensityField` when the volume IS the
   scene's air (a fog, a cloud bank that replaces the fog: one density, the fog's colour, nothing else in that air). Add the
   file's `volume` block to the scene's `/effects` (as `/effects` holding it when there is no list yet, else `/effects/-`) instead when it should STAND in the world beside the scene's fog with a colour,
   glow or shadow of its own (a green smoke, a glowing plume, two clouds of different colours): the `grid` and `field`
   blocks are needed either way, and the effect's `grid` row names that field. Then set `color` for what the smoke scatters
   the lights with, `emission` and `emissionColor` for a glow, `density` for how thick it is, and `selfShadow` above 0 to
   darken its far side from the lights (it costs more, so only where it shows). Several can stand in one scene (the march
   holds four placed media of every kind together). Keep the block's `"timing": {"fadeIn": 0, "fadeOut": 0}`: an effect with the default fade-in is not drawn at the first moment, so a still frame at second 0 would show nothing. Capture to look at its colour before the glow.
   Moving rigid pieces (a fracture: a GLB with one clip, from Houdini through Blender) and a model with node animation
   (a door, a wheel) are placed held on the clip's first frame: `document.patch {document: "scene"}` adding to `/nodes/-` `{"name": <node>, "kind": "gltf", "asset":
   <the id>, "animation": {"state": <clip>, "speed": 0}}` (without it the clip would loop from the start). Then cue the clip once at its moment in the project's sequence with
   `document.patch {document: "project"}`: add to `/sequence/actors/-` the actor `{"id": <node>, "node": <node>,
   "visible": true, "keys": [], "clips": [{"time": <second>, "clip": <clip>, "speed": 1, "playback": "once"}]}`, or, when
   the project has no `/sequence` yet, add `/sequence` as `{"actors": [that actor]}`. `once` holds the last frame, so the
   rubble stays down; before the cue the pieces stand at rest. Capture before and after the cue.
   A clip made for one character (a performance, not a walk that is reused anywhere) takes `"adjust": "final"` in its cue: the
   joints are then drawn as they were made, and the scene adds no foot fitting, lean, sway or look. `"height"` lets only
   the feet follow the ground's height, for a performance on uneven ground. Leave the field out for ordinary clips. Give the cue a
   `blend` (0.2 to 0.4 seconds) so the character eases into it.
   A performance the art agent published has its actor ready: `performance.actor {character, name, node, start, position,
   heading}` answers the patch for `document.patch`, with the path as keys when the character travels. Use it as it is.
   A bending shape (a GLB with morph targets and a clip of their weights: a flag, cloth, a growth) is placed as any
   model, and its clip plays on the scene's clock from the start, looping, so a waving flag needs nothing else. A
   one-off (a growth that happens once) is held and cued like the pieces above. To set a shape's weight yourself,
   add `"morph": {"<target name>": <weight>}` to the node (the art agent's reply names the targets); each becomes the
   parameter `nodes/<node>/morph/<target>`, which a route can move (a sail's billow on the bass). Capture at two times
   to see it move.
4. A warning means fix the model in Blender and import again with `ifExists: "version"`; the engine never edits a GLB.

Full contract: `docs/api/gltf-export.md` in the repository.

## What travels with the model

Hand a model over with what is wrong with it. Pass `notes` to `asset.import` (or `asset.set_notes` on the project's
copy): open faults, what was not checked, and what it cost when measured (frame time, count, size of the smallest parts
on screen). Read `notes` in `asset.inspect` before calling somebody else's model finished.
