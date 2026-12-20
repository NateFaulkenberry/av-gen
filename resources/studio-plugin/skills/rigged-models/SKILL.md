---
name: rigged-models
description: How the art agent changes a supplied rigged or animated model in Blender without losing its skeleton, skin weights or clips - a copy with a horn, antlers or a new material, FBX to GLB - with the helpers Studio's Blender prelude defines. Read before touching any model that has an armature.
---

# Rigged models in Blender

Marker: AVGEN-SKILL rigged-models

A model the person supplied is often close to what the brief needs but not quite: a horse that should be a unicorn, a
deer that should look stranger, a creature with one clip where the scene needs several. **Change a copy to fit the
brief.** That is expected, not a liberty: the person's file stays as it is in `references/`, and your copy is a new
asset with its own name and its own editable source. When the model already fits, import it as it is with
`asset.import` and change nothing.

Every `blender.run` starts with Studio's prelude, which defines the helpers below. Use them rather than calling the
importers and the glTF exporter yourself: their settings are the ones that keep a rig whole.

## The helpers

| Helper | What it does |
|---|---|
| `avgen_import_model(path)` | Imports a `.glb`, `.gltf` or `.fbx` (a path relative to the project, `"references/assets/horse.glb"`) with its skeleton, weights and every clip. Each clip becomes an action named as the file names it, kept on the armature. Returns `{armature, meshes, clips, bones, source, file}`. |
| `avgen_bone_names(armature=None)` | The bones, parents first, with their head and tail in scene coordinates (metres, Z up). Read it before you attach or animate anything. |
| `avgen_attach_to_bone(obj, bone)` | Makes a new part follow one bone: parented to the armature and skinned fully to that bone, so it joins the model's one skin and moves with every clip. Model the part in place first. |
| `avgen_export_rigged(asset, variant)` | Exports the armature, everything skinned to it and EVERY clip as `art/out/<asset>_<variant>.glb`, then reads the file back: it raises if a clip went missing, if there is more than one skin, or if the name would replace the model you imported. Returns `{path, clips, joints, skins, added}`. |
| `avgen_glb_summary(path)` | What a GLB holds (skins, joints, clip names), read from the file. Compare the supplied file with your copy. |

Pass `asset` on `blender.run` as `<asset>_<variant>` (`horse_unicorn`) so the scene is kept as
`art/src/blender/horse_unicorn.blend` beside `art/out/horse_unicorn.glb`.

## Editing a supplied rig

1. `info = avgen_import_model("references/assets/horse.glb")`; read `info["clips"]` and `avgen_bone_names()`.
2. Make the change:
   - **Add a part** (a horn on the forehead, antlers, a glowing crest): model it at the right place in scene
     coordinates (use the head bone's head and tail from `avgen_bone_names`), give it its own plain material, then
     `avgen_attach_to_bone(part, "Head")` with the rig's real head bone name. Never parent a part to a bone
     directly or join it into the body: the first is not part of the skin, the second can disturb the weights.
   - **Change a material**: edit the existing material's nodes (base colour, emission). Keep its name: the engine agent
     finds parts by material name. A new material gets a new plain name (`horn_pearl`, `antler_emit`).
   - **Change the shape a little** (longer ears, a thinner neck): edit vertices of the body in place. Do not add or
     remove bones, rename bones or apply the armature modifier: every clip is keyed by bone name.
3. `avgen_export_rigged("horse", "unicorn")`, then render a preview into `AVGEN_PREVIEW`.
4. `asset.import` the copy; the import reports the clip names it found. Say in your final paragraph which file it was
   made from and what you changed.

Keep each `blender.run` short: import, change and export in one run; a long job split over runs reopens the kept
`.blend` with `blendFile`.

## FBX

The engine reads GLB only. A supplied `.fbx` (a unicorn, a character) goes through Blender:
`avgen_import_model("references/assets/AnimatedUnicorn.fbx")`, then `avgen_export_rigged("unicorn", "glb")`. FBX names a
take `<armature>|<take>`; the import keeps the take's own name. Check `info["clips"]` and the export's `clips` agree,
then look at the bounds `asset.import` reports: an FBX in centimetres comes in 100 times too large or too small, and the
fix is the scale of the armature object in Blender before the export, never a scale on the scene node.

## What breaks a rig (and the helpers already avoid)

- Exporting with only the active action: every other clip is lost. `avgen_export_rigged` exports every action on the
  armature.
- A second armature or a stray object in the export (a motion-capture skeleton, a preview camera): only the armature you
  name and what is skinned or parented to it go out.
- Applying transforms or the armature modifier on a rigged model, or adding bones: the skin no longer matches its clips.
- One skin, at most 256 joints and four weights per vertex are what the engine takes (art-handoff).
