---
name: rigged-models
description: How the art agent makes moving rigid pieces from Houdini (a fracture, falling debris) into a skinned model, and changes a supplied rigged or animated model in Blender without losing its skeleton, skin weights or clips - a copy with a horn, antlers or a new material, FBX to GLB, new clips keyed on its armature (idle, look around, sit, wave, walk), and animation fetched from the web retargeted onto it - with the helpers Studio's Blender prelude defines. Read before touching any model that has an armature.
---

# Rigged models in Blender

Marker: AVGEN-SKILL rigged-models

A model the person supplied is often close to what the brief needs but not quite: a horse that should be a unicorn, a
deer that should look stranger, a creature with one clip where the scene needs several. **Change a copy to fit the
brief.** That is expected, not a liberty: the person's file stays as it is in `references/`, and your copy is a new
asset with its own name and its own editable source. When the model already fits, import it as it is with
`asset.import` and change nothing. When it is in another project, `asset.import` it by its full path first and open that
copy (`assets/models/...`) here.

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

## New clips on an existing armature

**A two-legged character that should act** (a gesture, a reaction, an emotion, a library clip made its own) goes through the character
tools instead: the character-performance skill. What follows is for other bodies and for simple loops.

A supplied character with one clip (a walk) often needs more: an idle, a look around, a sit, a gesture. Author them in
Blender on the model's own armature; each becomes one more animation in the exported GLB, beside the supplied ones,
under the name you give it. Name clips plainly and the same way across models: `Idle`, `LookAround`, `SitDown`,
`SitIdle`, `StandUp`, `Wave`, `Walk`, `Run`, `TurnLeft`. A scene plays a clip by that name.

| Helper | What it does |
|---|---|
| `avgen_new_clip(name, seconds, fps=None)` | Starts a clip on the armature: every bone keyed at rest on frame 1, the frame range set. Returns the action. |
| `avgen_key_rotation(bone, frame, (x, y, z))` | Keys `bone` turned by those degrees about the SCENE's axes (Z up). A model imported from glTF faces -Y: a nod is about X, a head turn about Z, a tilt about Y. Relative to the bone's rest pose and its parent. |
| `avgen_key_location(bone, frame, (x, y, z))` | Keys `bone` moved by those metres along the scene's axes from its rest place: a body bob, the hips lowering to sit. |
| `avgen_finish_clip(action, loop=True)` | Closes the clip (a loop's last frame repeats its first), keeps it on the armature with the others, and puts the pose back at rest. Returns `{clip, frames, seconds}`. |
| `avgen_clip_idle(name, bone, seconds, degrees, bob, root)` | A ready breathing idle: the chest bone rises and settles, the root bobs a centimetre. |
| `avgen_clip_look_around(name, bone, seconds, degrees)` | A ready look around: the head turns left, holds, turns right, holds, comes back. |
| `avgen_preview_clip(clip, frames=4, size=384)` | Renders that many frames of the clip side by side into one PNG strip, `art/preview/<armature>_<clip>.png`, on the CPU. Look at it before you export. |

Recipes (bone names are the rig's own: read `avgen_bone_names()` first; key the same bones at the start and the end):

- **Idle**: `avgen_clip_idle("Idle", bone="<chest>", root="<hips>")`. Add a slow tail or ear sway with a few small
  rotation keys if the creature has them.
- **Look around / look at an arrival**: `avgen_clip_look_around("LookAround", bone="<head>")`; for a one-way look
  (`LookLeft`), key the head (and a little of the neck) to 40-60 degrees about Z, hold, `loop=False`.
- **Sit down, then sit idle** (two clips): `SitDown` lowers the hips (`avgen_key_location`, about half the hip height)
  while the thighs turn forward (about 80 degrees about X) and the shins back, over about a second, `loop=False`;
  `SitIdle` starts from that last pose (key it on frame 1 and the last frame) with a small breathing turn of the chest
  in between, looping. A `StandUp` is `SitDown` reversed.
- **Wave or a gesture**: the upper arm up about the axis along the body's front (Y for an arm along X), then the forearm
  swinging 20-30 degrees back and forth two or three times, back to rest, about two seconds.
- **Walk cycle** (when the model has none): one loop of about a second; the thighs swing opposite to each other, about
  25 degrees each way, the shins bend on the back swing, the hips bob twice per cycle (down at each contact), the arms
  swing against the legs. Four-legged: the diagonal pairs move together. Prefer retargeting a real walk (below) when one
  exists for a similar body.

Keep a run short: author two or three clips per `blender.run`, then `avgen_export_rigged` (it exports every clip each
time, so a later run that opens the kept `.blend` adds to the set).

## Animation from the web, retargeted onto the model

When a motion is hard to key by hand (a natural walk, a sit on the ground, a dance), look for an existing animation file
to adapt.

**Where to look.** Prefer CC0 or public-domain animation packs that say so on their own page. The CMU Graphics Lab motion-capture database
is neither CC0 nor public domain: its own terms let its motions go into finished work, sold work too, and forbid reselling
the motion data, even converted to another format; and a conversion of it can carry stricter terms than the original (some
are non-commercial), so read the page the file comes from. Never sign in anywhere to get a file, never
use a paid store, never Mixamo (it needs an Adobe sign-in), never Substance 3D Assets. A file whose page states no
licence is not used. Read the licence on the page, then save the file with `reference.fetch_file`: the file's own https
URL, `pageUrl` (the page it was on), `licence` as the page gives it, and `licenceUrl` and `licenceText` when the page has
them. It lands in `references/web/` with a note of all that; a `.zip` is unpacked into `references/web/<name>/`.
Downloaded files are only ever opened by Blender in the sandbox and by AV Gen's importer; never run anything from one.

**Retargeting.**

| Helper | What it does |
|---|---|
| `avgen_import_bvh(path, scale=1.0)` | Imports a `.bvh` as its own armature with one action. Returns `{armature, clip, frames, bones}`. A `.glb` or `.fbx` animation comes in with `avgen_import_model`. |
| `avgen_guess_bone_map(source, target)` | A first `{target bone: source bone}` map by name: the same name, then common names (Hips, pelvis and hip; LeftUpLeg, thigh_l and lThigh; LeftArm, upperarm_l and lShldr; Spine and abdomen ...). Check it against both rigs' `avgen_bone_names`. |
| `avgen_retarget(source, target, name, bone_map=None, frames=None, root_motion=True, offsets=None, loop=False)` | Bakes the source's motion onto the target as a new clip `name`, one key per frame. Each mapped bone copies its source bone's turn from rest in the scene's axes, so different bone names, bone rolls and scales are fine; the top mapped bone (the hips) also copies the travel, scaled by hip height. Unmapped bones follow their parents. Returns `{clip, frames, mapped, unmappedTarget}`. |

1. `info = avgen_import_model("references/assets/sasquatch_a.glb")`,
   `bvh = avgen_import_bvh("references/web/sit_ground.bvh")`.
2. `bone_map = avgen_guess_bone_map(bvh["armature"], info["armature"])`, then fix and complete it by hand (spine
   chains differ in length: map the model's spine bones to the nearest source ones, leave extras unmapped).
3. `avgen_retarget(bvh["armature"], info["armature"], "SitDown", bone_map=bone_map, frames=(start, end))`. Take only the
   frames of the motion you want, and `loop=True` for a cycle cut at matching poses.
4. Both rest poses must be alike (a T-pose to a T-pose). When they are not (an A-pose arm against a T-pose source),
   `offsets={"LeftArm": (0, 45, 0)}` turns a bone by those degrees in the scene's axes; preview, adjust, retarget again.
   A four-legged model takes four-legged motion: a human's motion does not fit a horse.
5. Delete the source armature (`bpy.data.objects.remove(...)`), `avgen_preview_clip("SitDown")`, then
   `avgen_export_rigged(<asset>, <variant>, armature=info["armature"])`.
6. Say the source and its licence in your final paragraph (the `.source.json` beside the file has them).

## Moving rigid pieces from Houdini (a fracture, debris, tumbling blocks)

Houdini's `avgen_export_pieces` writes the pieces at rest (`art/work/<asset>/<asset>_pieces.obj`, a group per piece) and
their movement (`art/out/<asset>.motion.json`). One call makes the model the engine plays:

```python
for o in list(bpy.data.objects):
    bpy.data.objects.remove(o, do_unlink=True)
result = avgen_import_pieces("art/work/wall/wall_pieces.obj", "art/out/wall.motion.json", "wall", clip="Fall")
```

It imports the pieces as one mesh, makes a joint per piece at its pivot, skins each piece wholly to its joint, keys the
movement as one clip at the file's frame rate, and exports `art/out/<asset>.glb` with `avgen_export_rigged` (one skin,
the clip checked). Returns `{path, clips, joints, pieces, frames, seconds}`. Add materials to the mesh before it exports
if the pieces need a look (assign them in the same script, before the call returns, or call `avgen_export_rigged` again
after). At most 255 pieces in one model. Then `asset.import` the GLB and report the clip's name and length: the engine
agent cues it once at the moment it should happen.

## What breaks a rig (and the helpers already avoid)

- Exporting with only the active action: every other clip is lost. `avgen_export_rigged` exports every action on the
  armature.
- A second armature or a stray object in the export (a motion-capture skeleton, a preview camera): only the armature you
  name and what is skinned or parented to it go out.
- Applying transforms or the armature modifier on a rigged model, or adding bones: the skin no longer matches its clips.
- One skin, at most 256 joints and four weights per vertex are what the engine takes (art-handoff).
