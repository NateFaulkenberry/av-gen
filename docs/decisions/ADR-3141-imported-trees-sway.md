# ADR-3141: Imported trees sway in the wind

Status: accepted

## Context

The Enchanted Forest cinematic is built from trees the art agent makes in Blender and imports as GLBs. They stood
still in any wind:

- **A model node (`kind: gltf`)** reaches the wind only through ADR-360's wind body (`wind` on a group), a model
  calibrated for a 138 m monument with its own knobs (trunk, branch, foliage). The species controls every scatter
  layer uses (`wind::VegetationMotion`, ADR-055/938) did not reach a model node at all.
- **A scatter of a model** (`scene.create_node {kind: "scatter"}`, ADR-3123) is a procedural node, so its `motion`
  block already worked, but untyped, with no tree defaults, and with a defect: a model with two materials (bark,
  leaves, which every tree has) is drawn as one procedural per material, and the renderer measured the bend frame
  (root height, height) from each part's own mesh. The leaves bent about the canopy's own base and the crown came
  off the trunk, which is the failure scene/tree_rig.hpp describes. Terrain scatter layers had the same defect.

## Decision

- **A model node takes `motion`**, the scatter layer's block (same keys, same meaning), on a gltf or group node. At
  bake the node's combined world bounds give ONE frame (root at the bottom centre, the height) stamped on every mesh
  inside (`Entity::Sway`), as ADR-360 does for its body, so a GLB's meshes cannot separate. The shader
  (`meshSwayOffset`, common.wgsl) samples the field once at the root and runs wind_field.wgsl's own `windBend` and
  `bendDisplacement`, so a model node and a scatter of the same model sway identically. Four object-uniform lanes
  (ObjectUniforms grows 576 -> 640 bytes, inside the 768-byte stride); `swayGain.w` gates it, so every other draw is
  unchanged. Registered as `nodes/<name>/sway/<leaf>` with the scatter layer's nine controls. Each tree's randoms
  come from its name, so two copies differ in amplitude and flutter phase; the field's travelling gusts and spatial
  phase do the rest.
- **One bend frame per model in a scatter.** `ProceduralGeometry::windFrame` (runtime only) is the whole model's
  mesh-space bounds, set on the lead and every part where parts are made (procedural nodes and terrain scatter
  layers); the renderer measures the frame from it when set.
- **`"preset": "tree"`** (`wind::treeMotion`): resonance ~0.4 Hz, ~4% of the height at unit wind, soft limit 12%.
  The keys beside it override it; a save writes the numbers. Any other preset is refused.
- **Typed in the scene schema**: `motion` (a `$defs` entry, on gltf, group and procedural) and documented in the
  scene-authoring skill.
- A pure function of (uniforms, position, time): nothing new for seek or render ranges.

## Consequences

- An existing ecology layer whose asset has several materials and which sways now bends about the whole asset: its
  leaves no longer bend about their own base.
- `motion` on a node of another kind is refused at load (a procedural's is inside `procedural`).
