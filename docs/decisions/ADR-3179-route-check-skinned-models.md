# ADR-3179: The route check tests a skinned model by its triangles, limb by limb

Status: accepted (amends ADR-3154)

## Context

ADR-3154 made `camera.check_route` test a model part by its own triangles, so the space under a tree's limb is free
and a limb over the path is a limb, not a box. A skinned model was left out of that: it was one box around its pose
at the moment of the check. The hero oak of a scene is skinned (an armature over trunk and limbs, driven by the wind
through the node's `limbs` block), so a path through the gap under its limbs was refused as inside
the box, and a path into a limb was named only as "the oak".

## Decision

- **Skinned models are tested by their triangles.** Every vertex is skinned by the palette the rig holds when the
  check runs (the arithmetic the skinning shader does), and the triangle tree of ADR-3154 is built over that pose, once
  per model per check. A triangle carries the limb that moves it, the joint with the most weight over its three
  corners, so a hit is reported as `part: "limb_1_2"` (the joint's name; "<part>/<joint>" when the model has a part
  name of its own). The trunk, each limb and the crown are separate, and an overhead limb is named in `minHeadroom`.
  Plain node animation (ADR-3159) keeps its box around the clips' whole sweep.
- **The allowance for movement is measured, per vertex, and kept by height.** Sixteen slices of height each hold the
  most any vertex in them can move; a point is grown by the largest of its slice and the two beside it, as
  ADR-3154's curve does for a swaying tree. The travel is the larger of:
  - the clips the rig carries: the rest pose plus up to 128 poses spread evenly over all clips, the distance each
    vertex moves from the pose of the check, and
  - a hero tree's `limbs` block (strength above 0): every joint on a vertex's chain can bend by `maxBend` degrees, a
    bend of theta about a pivot r away moves a point by at most r x theta, so the sum over the chain bounds the
    vertex. The bound is taken 25 % wide (springs are held to the limit; the pivots are the rest pivots), and the
    scene's wind is not consulted: strength 0 or no `limbs` block gives no allowance from it.
  Every measured value is then widened by 10 % and 2 cm. A model with no clip and no `limbs` block is tested in its
  pose now with no allowance, and a note says so: nothing the check can see moves it.
- **No time dependence.** The pose is the one the engine has at the check; the allowance bounds every other pose the
  clips or the limbs can reach. The answer does not depend on wind that the check does not run.
- **Budget.** Models are cut up until 3 million skinned triangles have been built in one check; the rest fall back to
  the box with a note.
- **Same API.** No argument or schema changes. `part` can now be a limb name for a skinned model; `notes` says how its
  allowance was measured.
- **Morph targets.** A model with morph targets is tested by its rest triangles, as before. The morph-target branch is
  not on main when this lands. Follow-up: grow them by the sum of |weight| x the longest delta over the route's span
  once `Pose::weights` and the renderer's morph bounds are on main.

## Consequences

- The bound for a limb chain is loose for a long chain (a tip can be reported as reaching further than the springs ever
  take it). It errs towards reporting a limb the wind might put in the lens, never towards missing one.
- Building a skinned model's tree costs a skin of its vertices; a scene full of distinct skinned characters pays it
  per character on each check, up to the budget.
