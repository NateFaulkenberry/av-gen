# ADR-3195: The route check knows how far a model's shapes move it

- Status: Accepted (2026-12-23), eng/morph-followups. Closes the follow-up of ADR-3179 and a known gap of ADR-3160.
- Code: `src/scene/camera_route_scene.cpp` (`MorphState`, `skinnedShape`, `nodeClipSweep`).
- Tests: `tests/unit/test_camera_route_parts.cpp` (`[route][morph]`).

## Context

`camera.check_route` tests a skinned model by its triangles and allows for the travel its clips give it (ADR-3179).
Morph targets (ADR-3160) came to main beside it, and the check knew nothing of them:

- A mesh that only morphs (a flag, a cloth, a growth) is bound to a one-joint rig that plays its weights. The check took
  that for plain node animation and boxed it round its rest shape. A path the cloth swings into was called clear.
- A model whose default weights are not zero was tested in a shape it never has.
- A skinned model with morph targets, and a mesh moved and bent at once, were tested without their shapes.

## Decision

- **The shape now is the shape tested.** Positions carry the weights the pose holds at the check, blended as a draw
  blends them (the eight largest), before skinning.
- **A mesh that only morphs is tested by its triangles,** as a skinned model is. The space beside and under it is free.
- **Clips are sampled at every key of a `weights` channel** as well as evenly. Between two linear keys a vertex runs in a
  straight line, so the keys hold the furthest it goes. The travel is measured per vertex. This replaces the bound
  ADR-3179 proposed (the sum of |weight| times the longest offset), which would grow a whole flag by the reach of its
  free edge.
- **A weight the scene sets by name** (`morph` on a node) is a parameter a cue or a route can move. It is allowed for from 0
  to 1, and where it stands. A weight driven past 1 is not covered.
- **A mesh the file's animation also moves** keeps its box round the whole sweep (ADR-3159), now round the shape it has at
  each time.
- **A part that rises counts where it rises to.** The allowance is kept by height. It was filed under the height a vertex
  has now, so a part that a clip lifts past the top of the model was allowed nothing up there. It is now filed under every
  height the vertex passes through. This applies to skinned clips too.
- Past the triangle budget the box is grown by the sum of |weight| times each target's longest offset.

## Consequences

- The report's fields do not change. `notes` can say "the shapes it can be set to".
- An answer near a morphing or an animated skinned model can change, always towards what is drawn.
- The allowance has no direction: a sheet that swings one way is allowed the same distance the other way.
