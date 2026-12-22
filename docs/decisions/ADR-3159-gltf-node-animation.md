# ADR-3159: Plain glTF node animation plays: a moved mesh node is a joint of a rig the importer makes

Status: accepted

## Context

The importer (ADR-086) played animation only on a skin's joints; a channel on any other node was dropped, and a file with
animations and no skin warned that they were ignored. An art agent that exports a door, a wheel or a sliding part from
Blender or Houdini as node animation therefore got a model that stood still. ADR-3149 worked round it with a skeleton per
rigid piece. The owner approved the engine learning to play node animation.

## Decision

- **One extra rig per file, made by the importer.** The nodes that an animation channel (translation, rotation or scale,
  any interpolation) targets are *moved*. A plain mesh node (no skin) that is moved, or has a moved ancestor, becomes a
  joint of a rig named `nodes`, with every node above it; its primitives are bound wholly to that joint (one influence,
  weight 1, identity inverse bind), and the entity's own transform is left identity, as a skinned mesh's is. The joint's
  model matrix is then the node's world matrix at the clip's time, with the whole chain from the scene root, so a child
  rides its parent, a mesh on an animated node moves, and one on a node that no animation moves stays baked into world
  space as before. `SkinnedRig::nodeAnimation` marks the rig.
- **The clips are the file's animations** on that rig, built by the same code as a skin's (LINEAR, STEP and CUBICSPLINE
  are all read; nothing is refused for its interpolation). A file may have skin rigs, the node rig, or both; an animation
  that moves both lands as a clip on each rig, by the same name. An animation that moves nothing the engine draws (a light,
  a camera, a node with no mesh at or below it) is dropped with a warning that says so. More than 256 moved mesh nodes
  (the palette's size) is not played, with a warning that says to join the parts that move together.
- **Playing is the skinned clip path, unchanged**: the `animation {state, speed, blend, phase}` keys, a sequence clip cue
  (`playback` auto, once or loop, `speed`, `offset`, `then`), the player's states (one per clip, looping by default, as a
  skinned rig's), the distance policy and `updateRigs`. The pose is a pure function of the timeline second (ADR-086), so a
  seek lands on what play reached and a seek back before a cue stands the part again; nothing here keeps state. Auto
  playback measures the clip as it does any other: a turn that ends where it did not begin is a one-shot and holds.
  Placing the model held on the clip's first frame (`speed: 0`) and cueing it, as ADR-3149 does for pieces, works the same.
- **Bounds and culling** are the skinned ones, per part: each primitive's box follows its joint (`posedMeshBounds`), so a
  part that swings out of its first box is neither culled nor shadowed wrongly.
- **Wind (ADR-3141) and limbs (ADR-3142).** The sway of `motion` is applied by the static draw's vertex shader, not the
  skinned one's, so a node-animated model does not take it today (a skinned character never did); the two are not
  combined, and a moving rigid part is not a tree. `limbs` builds a spring skeleton over a model's *bones*; it skips the
  node rig and warns, so a model with node animation keeps playing its clips. A model that both sways and has a moving part
  is two models.
- **The route check (ADR-3154)** tests a part moved by node animation as one box around everything its clips sweep it
  through: its mesh's box carried by the joint at each clip's keys and at 128 even steps, plus the rest pose, grown by a
  hundredth. It is conservative (a door's whole arc, not where it is at the moment of the check), pure in the clips, and a
  note in the report says the part is a box, not triangles. A part no animation moves is tested by its triangles as before.
- **Tools** need no change: `scene.get_node` and the asset info list a model's rigs and clips (`rigDetail`, `clipDetail`),
  and the node rig is one of them, with its clips by their names.
- **Skills**: art-handoff says a rigid moving part is exported as node animation, with no armature; art-apps says so in
  chain 11 and keeps the skinned route for a fracture (one mesh and one draw beat a draw per piece).

## Consequences

- A moved mesh node is its own entity and draw (a skinned draw, with its own palette slice), where pieces skinned to one
  mesh were one draw: use ADR-3149's route for many pieces, this one for a few parts.
- A moved mesh is a skinned mesh: it takes no `motion` sway and no wind body offset.
- A node-animated file's rig is a rig to anything that counts rigs: the pose-rate policy applies (a part farther than 15 m
  is posed at 20 Hz unless the node sets `animation.farHz` or `updateHz`), so a fast wheel in the distance steps; set
  them on the node to ask for every frame.
- Morph-target weights are still dropped (as before).

## Proof

- `tests/unit/test_gltf_node_animation.cpp` (a glTF written by `tests/support/node_animation_fixture.hpp`): the import (one
  rig, four joints, three clips, the unmoved box a plain entity, no warnings); a 90 degree turn at several times, a child
  at the end of a moving parent, a STEP translation on both sides of its key, a CUBICSPLINE translation with zero tangents
  and a LINEAR scale; through the engine, the `animation` key, a cue once (stands before, holds after), a loop, auto,
  played at 60 fps against sought at seven times, and sought back to before the cue; a part's posed box follows the turn;
  `limbs` leaves the clips playing; the route check's swept box and its note.
- `tests/rendering/test_gltf_node_animation_gpu.cpp`: the child box is drawn standing out, then up; the unmoved box draws the
  same pixels; a fresh engine and renderer sought to the middle of the turn draw the played image's hash.
- Hidden `[.blender]` (`tests/integration/test_gltf_node_animation_real.cpp`): the real Blender keys a cube's rotation,
  exports a GLB, and the engine plays it (a quarter turn after the cue, half way a half second into it, sought equals played).

The tests failed before the importer change: the file loaded with no rig and a warning that its animations were ignored.
