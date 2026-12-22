# ADR-3140: The art agent edits a supplied rigged model as a copy in Blender, keeping its skeleton, weights and every clip

Status: accepted

## Context

The Enchanted Forest project (129-enchanted-forest, readiness §4, §5, §9) supplies rigged GLBs: aliens with 26 to 73
clips each, but animals and Sasquatches with ONE clip each, and a unicorn as an FBX. The brief needs Sasquatches sitting
at a campfire and looking at arrivals, wildlife that idles, walks and looks, and magical variants (a horse with a horn).
The owner decided on 20 December that the art agent authors the missing clips in Blender.

What stood in the way:

- **Nothing told the agent how to edit a rig.** Blender's glTF exporter keeps armatures and actions only with the right
  settings; exporting with the active action alone silently drops every other clip; joining a new part into the body or
  parenting it to a bone takes it out of the one skin the engine reads; the glTF importer's bone shapes come back as an
  extra mesh; FBX names a take `<armature>|<take>`. None of this had a test.
- **The art-apps chooser said "The person supplied a model: no application: asset.import"**, which reads as "never
  change a supplied model".
- **FBX** cannot be imported by AV Gen at all.

## Decision

### Helpers in the Blender prelude

`artPrelude` (ai/art_lane.cpp) now ends with Python helpers after the CPU-and-small rules and before the agent's script.
They run inside the same sandbox as the rest of the run (they read the project, write only `art/`), so nothing about the
security of the lane changes. They are code the agent calls, not settings it has to remember:

- `avgen_import_model(path)`: `.glb`/`.gltf` (bone heuristic BLENDER, so the file's joint axes come back exactly, and
  no bone-shape mesh) or `.fbx` (animation on, leaf bones kept, the take renamed to its own name). Every new action is
  given a fake user and stashed as a muted NLA track on the armature; a glTF action named `<clip>_<armature>` is
  renamed to the clip's name in the file. Returns the armature, meshes, clip names, bone count and, for a GLB, what the
  file itself holds (read from its JSON chunk).
- `avgen_attach_to_bone(obj, bone)`: parented to the armature and skinned 100% to one bone (a vertex group and an
  armature modifier), so a horn joins the model's one skin and follows every clip.
- `avgen_export_rigged(asset, variant)`: `art/out/<asset>_<variant>.glb`, with ACTIONS mode, skins on, force sampling,
  rest position as the bind pose, `use_selection` on the armature and what is skinned or parented to it only (not a
  motion-capture skeleton or a preview camera), no cameras or lights. It then reads the written file back and raises if
  any action on the armature, or any clip of a file imported in the run, is missing, or if the file has more than one
  skin. It refuses a name that would replace a model imported in the run (the same path, or the source's own stem
  without a variant), so the result is always a copy. `export_anim_single_armature` is off: on, the exporter also
  exports every unrelated action in the file (a BVH's own take showed up as a clip of the model).
- `avgen_glb_summary`, `avgen_bone_names` to compare and to find bones.

Studio's existing epilogue keeps the scene as `art/src/blender/<asset>.blend` when the run names the asset
(`horse_unicorn`), so the copy has its source beside it.

### What the agents are told

The art role's Blender text says a supplied model that is close to the brief is the agent's to change, as a copy under
`art/out/<name>_<variant>.glb`, leaving the person's file as it is; a model that already fits is imported as it is. The
art-apps chooser splits the old row into "already fits: asset.import" and "needs a change: Blender, on a copy". A new
skill, `rigged-models`, preloaded for the art agent when Blender can run, documents the helpers, the edit recipe, FBX,
and what breaks a rig. art-handoff points at it.

### Clip authoring

New clips are keyed on the supplied armature in Blender and exported beside the supplied ones:

- `avgen_new_clip(name, seconds, fps)` starts an action with every bone keyed at rest on frame 1;
  `avgen_key_rotation(bone, frame, (x, y, z))` keys a turn about the SCENE's axes (converted through the armature's
  world rotation and the bone's rest orientation, so "a head turn is about Z" holds whatever the rig's bone rolls or an
  FBX's 90-degree armature); `avgen_key_location` keys a move in metres the same way; `avgen_finish_clip` closes a loop
  (the last frame repeats the first), stashes the action as a muted NLA track and resets the pose.
- Two presets, `avgen_clip_idle` (breathing) and `avgen_clip_look_around`; the skill has recipes for sit down and sit
  idle, a wave and a walk cycle, and plain shared clip names (`Idle`, `LookAround`, `SitDown`, `SitIdle`, `Wave`, `Walk`)
  so a scene can name the same clip on every creature.
- `avgen_preview_clip(clip, frames, size)` renders up to 8 frames at up to 384 pixels (256 at first; the default is 384) on the CPU (Cycles, 8 samples, a
  temporary orthographic camera and sun framed on the skinned meshes) and writes one strip,
  `art/preview/<armature>_<clip>.png`. Temporary frames, camera, light and world are removed afterwards. (art/preview
  PNGs show as cards in the rail through separate work.)

### Retargeting

Motion fetched from the web (reference.fetch_file, ADR-3102 amendment) is retargeted onto the model in Blender:

- `avgen_import_bvh(path)`: Blender's BVH importer, Y up to Z up (what motion-capture files are).
- `avgen_guess_bone_map(source, target)`: names normalised (prefixes like `mixamorig:`, side suffixes `.L`, `_l`), then
  a short table of common equivalents (Hips/pelvis/hip, LeftUpLeg/thigh_l/lThigh, LeftArm/upperarm_l/lShldr,
  Spine/abdomen ...). A first guess the agent checks.
- `avgen_retarget(source, target, name, bone_map, frames, root_motion, offsets, loop)`: baked by matrix, not by
  constraints. Per frame, each mapped target bone takes its source bone's world rotation relative to that bone's rest
  (`delta = R_pose * R_rest^-1`), applied to its own rest orientation in the target's space; the local key is solved
  from the parent's solved pose (`basis = (P_parent * Rest_parent^-1 * Rest_bone)^-1 * desired`), parents first, so no
  depsgraph update is needed per bone. Different bone names, rolls and units are all handled by this; differing rest
  poses are the agent's to correct with `offsets`. The top mapped bone also copies the source's travel from the first
  frame, scaled by hip height (the source's from its evaluated first frame, the model's above its lowest mesh vertex: a
  glTF-imported armature has no real leaf-bone tails). Constraints plus a bake were the alternative; they need matching
  bone axes or per-bone offset tuning to be right, which the matrix form does not.

### Verification

- Always run (`[ai][art][rig]`, `[rig][skills]`): the prelude carries every helper with its load-bearing settings and
  still ends with the agent's script marker; the role text, the skills and the chooser say what is above.
- Hidden `[.blender]` cases on a rigged model the test makes itself (eight bones, one clip; never a person's asset), with
  the real Blender and blender-mcp, under tools/gpu-lock.sh:
  - a supplied GLB edited as a copy (a horn skinned to the head, a material changed): the copy has the same joints by
    name, the same palette, the same Walk length, two skinned meshes with every influence in the palette and summing to
    one, the body's vertex count unchanged, the original's sha256 unchanged, no `art/out/creature.glb`, the `.blend`
    kept; an export under the source's own name is refused;
  - a supplied FBX becomes a GLB with its eight joints and its `Walk` (the take's own name);
  - four authored clips plus the supplied one load in the engine with their names and states; played through
    `sampleClip`, the head has turned 40 degrees about Y a fifth into LookAround and is back at rest at the end, the hips
    have dropped 0.45 m at the end of SitDown, the legs still swing 25 degrees in Walk; the preview strip is 512 x 128;
  - a BVH the test writes (Y up, centimetres, Poser names) retargeted with the guessed map: halfway, the head has turned
    30 degrees about Y and the hips have travelled 0.76 m along the ground (40 cm scaled by 0.95 / 0.50); the BVH's own
    take is not exported.

## Consequences

- The art agent can turn a supplied creature into the variant a brief needs and give a one-clip creature the clips a
  scene needs, without losing what the file already had, and the person's file is never changed.
- The prelude grows by about 600 lines of Python per run; it is parsed in milliseconds and defines functions only.
- Authored clips are keyframed by hand or from a few presets, so they are simple; a natural motion comes from retargeting
  fetched motion capture.
