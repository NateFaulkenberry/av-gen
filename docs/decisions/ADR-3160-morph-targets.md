# ADR-3160: Morph targets: bending shapes from Houdini or Blender play in every pass

Status: accepted

## Context

Houdini animated geometry, milestone 2 (127-houdini, 06-vdb-m2-and-animated-geo.md, 2.4): a bending shape (a flag,
cloth, a growth, a deforming object) must reach the engine and play deterministically. Milestone 1 (ADR-3149) moved
rigid pieces as a skeleton; a skeleton cannot bend a sheet. The importer dropped morph targets and their `weights`
channels with a warning. Apprentice writes no glTF, FBX or Alembic, and Vellum (GPU) does not cook in the art sandbox.
The plan is 127-houdini/07-morph-targets-plan.md.

## Decision

### Import

- Per primitive: `POSITION` and `NORMAL` offsets per target into `MeshData::morph` (target-major). A target with no
  `NORMAL` offsets gets them from its own shape (its smooth normals less the rest normals): exact at weight 1, which is
  how a keyed simulation plays each key. `TANGENT` offsets are not read: the vertex carries no tangent.
- Names from `mesh.extras.targetNames` (Blender writes the shape key names), read through fastgltf's extras callback.
- Default weights from the node's `weights`, else the mesh's.
- At most 256 targets a mesh; more, or a target whose offsets are not one `VEC3` per vertex, draws the mesh without
  them, with a warning. A `weights` channel of the wrong width, or on a node with no targets, is dropped with a warning.

### Weights are part of the pose

`Pose::weights`, parallel to `Skeleton::morphRest` (the defaults) and `morphNames`; `Skeleton::morphRuns` gives each
morphing mesh node's run. `AnimationClip::morph` holds the `weights` channels (`MorphChannel`: a run, glTF's three
interpolations). `sampleClip` writes them, `blendPose` cross-fades them, `SkinnedRig::evaluate`, `hold` and
`adoptPose` keep `previousWeights` beside `previousPalette`, and a seek reseeds both. So the weights are a pure function
of (states, entry times, now): seek = play, cues, `speed` and cross-fades come with the rig. Inertialized transitions
treat weights as a cross-fade. A weights channel is the third channel type a clip carries, beside joint channels and
(ADR-3159) plain node channels.

### One rig plays them

A skinned mesh's weights run on its skin's rig. An unskinned morphing mesh is bound wholly to a one-joint rig the
importer adds (the joint is the identity; the entity keeps its node's world transform), so every morphing mesh is drawn
by the skinned path and needs nothing the skinned path does not already have: LOD chains, batching and the overdraw
diagnostic decline it as they decline any skinned mesh.

### The GPU: a vertex-stage morph from a storage buffer

- `morphDeltas` (skinned object layout, binding 3): every morphing mesh's offsets end to end, a (position, normal) vec4
  pair per vertex per target, built on mesh upload; at most 256 MiB (what an object-record float addresses exactly) or
  the device's storage binding limit.
- The rig's slice of the joint buffer gains, after its two palettes, two mat4s per run: this frame's and last frame's
  **active targets**, up to 8 (target, weight) pairs, largest |weight| first (`scene::activeMorphTargets`, ties to the
  lower target), unused pairs zero.
- `ObjectUniforms::morph` (672 bytes now; the batch's slot pad shrinks by one vec4): (first offset, vertex count,
  record, 1). Zero on every other draw, and the vertex stage takes no morph branch.
- `morphVertex` in `pbr_skinned.wgsl` adds the active offsets in bind space, then the skin applies: shadows, the depth
  and depth+normal prepass and the lit pass all run it, and last frame's record feeds the velocity target. With no active
  target the vertex is returned exactly as it came.
- Rejected: a compute pre-pass writing deformed vertices (a buffer per instance and per previous frame, a pass, and
  ordering against skinning in the vertex stage) for no saving at the sizes the art route produces.

### Bounds, the path tracer

The cull box grows by Σ|w|·reach (each target's longest offset), which bounds any weights. The path tracer applies the
same active targets on the CPU (`scene::morphVertex`), this frame's and last frame's, before its CPU skinning.

### A scene key

`"morph": {"<target>": weight}` on a gltf node overrides that target's weight across the model, after the clip; each
entry registers `nodes/<name>/morph/<target>`, so a route can move it. A routed change while the clock stands re-poses
the rig. An unknown name is a warning listing the names the model has. Typed in the scene schema; docs/project-format.md.

### Wind

The skinned vertex stage runs no wind or sway, so a morphing mesh does not sway: a cloth or flag sim carries its own
wind, and stacking the engine's would double it.

### The art route

- Houdini: `avgen_export_point_cache(node, asset, frames, fps)` writes the rest OBJ, every frame's point positions
  (float32) and `art/out/<asset>.pointcache.json`; fixed topology is required and checked.
- Blender: `avgen_import_point_cache(cache, asset, clip, tolerance, max_keys=48)` matches vertices to points by rest
  position, compresses the frames to the fewest key shapes that linear interpolation between neighbours reproduces
  within the tolerance (default 0.2% of the mesh's size; relaxed until `max_keys` fit), keys them as shape keys with a
  triangle ramp (two keys on at any moment, so at most 2 targets blend) and exports the GLB with morph targets, morph
  normals and the weights clip. `avgen_export_morph(asset, obj)` exports shape keys authored in Blender. Both check the
  file. Kept in `ai/art_morph.cpp`, included by the Blender prelude.
- Skills: houdini-authoring (the helper, a generic CPU deform recipe), art-apps (chain 12), art-handoff (placing it and
  the `morph` key).

## Consequences

- 32 bytes a vertex a target on the GPU; at most 8 targets blend a draw.
- Measured at 1080p, a 10k-vertex sheet with 8 active targets filling the frame (two runs, medians of 60 frames): depth
  pass 0.071 to 0.078 ms against 0.070 to 0.071 ms for the same sheet with no morph data; the whole frame is within its
  run-to-run spread (8.8 to 10.5 ms, fragment bound).
- fastgltf's parser refuses a node that carries `weights` (its node parser inverts the success check), so node default
  weights are read but no file carrying them loads; Blender writes mesh weights only. Upstream fix needed.
- A mesh both moved by plain node animation (ADR-3159) and morphed is one rig: its weights run on the node rig, beside
  its joint. The one-joint morph rig is marked as the node rig is (`nodeAnimation`), so a limb tree does not take it.
- `camera.check_route` (ADR-3154) tests a morphing mesh by its rest box, not grown by its weights.

## Proof

- `tests/unit/test_morph_targets.cpp`: import (offsets, derived normals, names, defaults, the one-joint rig, a skinned
  mesh's weights on its skin's rig), the three interpolations and cross-fades, the active-target order, seek = play and a
  seek's reseed, the refusals, the cull box, the path tracer's morphed and previous positions, the `morph` key as a
  parameter, and the helpers in both preludes.
- `tests/rendering/test_morph_targets_gpu.cpp`: the free edge moves and the pole does not; the lit frame, its shadow and
  the depth view are the pixels of the same shape baked into a plain mesh (0 differing); skin + morph equals node +
  morph (0 differing); motion vectors only while it morphs; zero weights hash-equal to the sheet with no morph data; a
  cold renderer's hash; `[.perf]` the cost; `[.preview]` review frames.
- `tests/integration/test_morph_targets_real.cpp`: `[.houdini]` a sheet waved by a VEX wrangle over 24 frames on the
  real Houdini, then the real Blender and the engine; `[.blender]` a cache written here, the drawn shape at a keyed frame
  within 1 mm of the cache, and compression (24 frames to 8 keys at 5 cm).
