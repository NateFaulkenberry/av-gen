# ADR-3142: Hero trees: an imported skeleton driven by the tree's spring physics

Status: accepted

## Context

A tree near the camera needs limbs that move on their own, which a whole-model bend (ADR-3141) cannot give. The
engine has the physics for it in scene/tree_rig.hpp (a skeleton over the generated tree, tiered spring-damped joints,
per-joint phase and limit, transform inheritance), but nothing in the engine steps it: only tests do. And it is
stateful: a pose depends on the frames before it, so a render that starts at frame N, a seek and a play would disagree
(the engine-seek-not-play hazard).

## Decision

- **Opt-in by a node key**, `limbs: {strength, maxBend}` on a gltf node, not by bone names or glTF extras: it is
  typed in the scene schema, tunable without re-exporting (`nodes/<name>/limbs/strength`, `limbs/maxBend`), and a
  character's rig can never be taken over by a naming accident. Extras need exporter options an agent can forget.
- **`buildImportedTreeRig`** makes a TreeRig over the model's own skeleton. A joint's tier comes from its name when it
  says (`trunk`, `limb`, `branch`/`twig`, any case: what the Blender helper writes), else from the topology: the trunk
  is the chain from the root through the largest subtree, a chain leaving it is a primary limb, anything further out
  secondary. A chain's first joint is anchored (a quarter of its tier's compliance). Per-joint phase from a hash of the
  node's name.
- **The bend is applied in each bone's rest frame.** Blender's bones are not pure translations (a horizontal limb's
  frame is turned so +Y runs along it). TreeRig keeps the rest model rotations Q; `TreeAnimator::pose` writes
  `rest * (Q^-1 B Q)`, so with an unbent parent the joint's model rotation is exactly `B Q`, and a bent parent's B
  composes on top. The generated rig keeps no Q and is unchanged.
- **The pose is a pure function of time.** `TreeAnimator::replay` resets and integrates the last 8 s before t from
  rest on an absolute 1/30 s grid plus one partial step to t. Frame N rendered directly, reached by play, after a scrub
  or in a render range is the same pose to the bit; there is no warm-up state. The start-up transient left is
  exp(-zeta omega 8 s), ~2% of the lean for the trunk, and it slides smoothly with t. The step is TreeAnimator::step,
  unchanged.
- **Driven by the scene wind field** sampled at the tree's root at each step (direction into model space, strength,
  gust), times `strength`.
- **Wiring.** At bake the node's rig (the first skinned entity's) is set `enabled = false`, so `updateRigs` leaves its
  palette alone; after `updateRigs` each frame `driveLimbTrees` writes the palette at t and the previous palette at
  t - dt (reused from the last frame when the times match), both pure.
- **Blender**: `avgen_add_wind_rig` and `avgen_export_wind_tree`, in their own file (src/ai/art_tree_wind.cpp) and
  included by the prelude. The rig is read from the tree's own structure: the tallest piece of wood is the trunk
  (`trunk_joints` bones), every other piece of wood a limb, the longest `max_limbs` get `limb_joints` bones, the rest
  ride the trunk; foliage pieces are bound whole to the nearest bone. The art-apps skill says when to use it.

## Cost

CPU per hero tree per frame: 240 steps x joints, twice when the previous frame's palette cannot be reused. The real
hero tree the helper was tried on rigged to 124 joints. Meant for a few trees near the camera; a forest is ADR-3141.
