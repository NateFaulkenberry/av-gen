# ADR-3149: Houdini animated geometry, milestone 1: rigid pieces reach the engine as a skinned model

Status: accepted

## Context

The roadmap's "Houdini animated geometry" (2 to 4 ew) asks for meshes animated in Houdini (a rigid-body fracture
playing out, cloth, a growing or deforming shape) to reach the engine as something it plays deterministically, with no
new library (127-houdini, 06-vdb-m2-and-animated-geo.md, part 2).

What constrains it:

- **The engine plays skeletons only.** The glTF importer (ADR-086) imports skins and joint clips; an animation that
  moves no joint is dropped with a warning. There are no morph targets and no animation of a plain node.
- **Clip playback is already the seek rule.** `AnimationPlayer` works the pose out from the clock; a sequence clip cue
  (ADR-821) plays `once` and holds the last frame, and a scrub backwards means the earlier state again (ADR-089).
- **Apprentice's exits.** OBJ only for geometry: no glTF, FBX or Alembic. RBD Bullet sims run on the CPU; Vellum does
  not (GPU tools).
- **Blender's lane** already exports an armature, its one skin and every clip, and checks the file (ADR-3140).

## Decision

### Route: rigid pieces as a skeleton (no engine change, no new library)

A fracture, debris or tumbling blocks are rigid pieces. Each piece becomes a joint, skinned wholly, and the movement one
clip. Rejected or deferred:

- Alembic through Blender: Apprentice does not write Alembic.
- Morph targets from a point cache (bending shapes): engine import and GPU blending, about 2 to 3 ew. Milestone 2.
- A vertex-animation texture: about 2 ew; the alternative for very dense meshes.
- Teaching the importer to play non-skinned node animation: about 1 ew; not needed while Blender makes the skeleton. (Done in ADR-3159: a few rigid parts now go as node animation with no skeleton; this route stays for a fracture, where one mesh and one draw beat a draw per piece.)

### Houdini: `avgen_export_pieces(node, asset, frames=(first, last), fps=None, name="name")`

- Takes unpacked polygons with a primitive `name` per piece (the recipe unpacks an RBD solver's packed output,
  transferring `name`; packed input is refused with that instruction).
- Writes `art/work/<asset>/<asset>_pieces.obj`: the pieces at the first frame, through Houdini's own OBJ writer, with a
  primitive group `piece_<i>` per piece (OBJ groups).
- Writes `art/out/<asset>.motion.json`: fps, frame count, each piece's name, group, pivot (its rest centroid) and point
  count, and per frame each piece's move and turn from the first frame, `[tx, ty, tz, qx, qy, qz, qw]` (metres, Y up),
  fitted from the piece's points (Kabsch), so it holds for any rigid motion whatever the solver writes.
- Refuses: more than 255 pieces (the joint palette is 256), a piece that gains or loses points, an empty range.

### Blender: `avgen_import_pieces(obj, motion, asset, clip="Play")`

Imports the OBJ as one mesh with a vertex group per piece (`import_vertex_groups`), makes an armature with a bone per
piece at its pivot (along +Y, no roll, so the bone's frame is the scene's), skins the mesh to it, keys each bone's
location and rotation per frame from the motion file (Houdini's Y up turned to Blender's Z up as the OBJ importer turns
the mesh), sets the scene's frame rate to the file's, and exports `art/out/<asset>.glb` through `avgen_export_rigged`
(one skin, the clip checked). Kept in `ai/art_pieces.cpp`, included by the Blender prelude.

### The engine agent

Places the GLB held on the clip's first frame (a scene node with `animation: {state: <clip>, speed: 0}`; without it a
rig's default state loops the clip from time zero, so the wall would fall before its moment), and cues the clip once in
the project's sequence (`/sequence/actors`, `playback: "once"`). Both by `document.patch`. Before the cue the pieces
stand; after it the clip plays and holds its last frame; a seek before the cue shows them standing again.

### Skills

houdini-authoring (the helper and an RBD recipe), rigged-models (the Blender helper), art-apps (chain 11, and that
bending shapes cannot reach the scene yet), art-handoff (the two patches).

## Consequences

- Up to 255 pieces a model; more means two models or a coarser fracture.
- One draw for all the pieces (one mesh), one palette upload per posed frame.
- Bending shapes (cloth, flags, growth) are not covered; the plan for milestone 2 is morph targets (06-..., 2.4).
- A coarse bending shape could already go through the same route with soft weights over a few hundred joints; not built.

## Proof

- `tests/unit/test_rigid_pieces.cpp`: a pieces model built as Blender writes one; held at rest before the cue, a cue
  plays it once and holds; played at 60 fps or sought straight there, the joint matrices agree; a backward seek stands
  the pieces again; each piece rigid; both preludes carry the helpers.
- `tests/rendering/test_rigid_pieces_gpu.cpp`: the falling piece is drawn standing, then down; the still piece draws
  the same pixels; a fresh engine and renderer sought to the middle of the fall draw the played image's hash.
- `tests/integration/test_art_lane.cpp`, fake `claude`: Houdini's pieces, Blender's GLB, the import, the held node and
  the cue.
- Hidden real cases (`tests/integration/test_rigid_pieces_real.cpp`): `[.houdini]` a box cut into 12 pieces by
  Voronoi Fracture and dropped 2 m onto a ground plane by the RBD Bullet Solver SOP on the CPU (Houdini 22.0.508
  Apprentice), 36 frames exported, then made a GLB in the real Blender and played by the engine (the pieces move after
  the cue; a seek agrees with play); `[.blender]` pieces written by the test, imported, exported and played with the
  expected move and turn. Houdini's preferences were unchanged.
- RBD Material Fracture did not cook in the art sandbox (its OpenCL nodes find no device there), so the recipe uses
  Voronoi Fracture, which is CPU only.

The helper tests and the real Blender case failed before the helpers existed (`avgen_import_pieces` not defined). The engine-side tests (CPU playback, GPU) guard
behaviour that needed no engine change; the first CPU run showed that a rig loops its clip from time zero, which is why
the node is placed held.
