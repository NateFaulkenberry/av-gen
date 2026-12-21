# ADR-3154: The route check tests each part by its surface, the ground under the eye, and what is overhead

Status: accepted (amends ADR-3125)

## Context

`camera.check_route` (ADR-3125) tested a model as one oriented box per part. A walk along a path through a hollow built
in Houdini showed the limit: the imported ground mesh spans the whole path, so its box encloses the eye, and a hero
tree's limbs reach over the path, so the tree's box does too. The agent had to leave both out with `ignore` and measure
clearance by hand, which is the check not doing its job for the two things it most needs to know about.

## Decision

- **A model part is tested by its triangles.** A bounding-volume tree (`scene/camera_route_mesh.hpp`) is built once per
  mesh in its own space and shared by every placement of it: a median split on the triangle centroids, four triangles to
  a leaf, ties broken by triangle index so the tree and every answer are deterministic. Queries are the nearest triangle
  to a point (with a bound, so a far part costs a box test) and the first triangle a vertical ray meets. A part is
  entered through its entity transform: the eye is taken into the part's space, and the distance is scaled by the
  smallest scale, which can only understate it. The part's name (the glTF node or primitive under the model's node) is
  reported as `part`, so a post is "fence / post" and a limb is "oak / limb". A model exported as a single primitive has
  one part name; its triangles still separate the trunk from the limb, and the report gives where the eye was.
- **Ground.** The ground under the eye is the highest of the terrain's surface (procedural, or the height image of
  ADR-3143, which `TerrainQuery` already reads) and any part that is ground. A part is ground when at least 70 % of its
  surface area is flat (a normal within about 45 degrees of vertical), it is upright, at least 5 m wide and no more than
  a third as tall as it is wide: an imported ground mesh, a bowl, a deck. Its flat faces are what the eye is measured
  above (a vertical ray down; or up, when the eye is under it); only its steep faces are walls to keep away from. So a
  mesh the path runs over is never an obstacle for enclosing the path. The report gives `minGround`, the least eye
  height on the route and where, and a ground problem when it drops under `groundClearance` (default: `radius`, which is
  what the terrain check always used). A long limb is not ground: a round limb's surface is about half flat by this
  measure, under the 70 % line.
- **Overhead.** At every sample a vertical ray up (30 m) finds the first thing above the eye. `minHeadroom` is the least
  room found; under `headroomClearance` (default 0.5 m) it is a problem of kind `overhead`, unless the same part is
  already a contact problem at that sample. A ground mesh's flat faces are not overhead (a floor is not a roof); its
  steep faces are.
- **Scatter.** Each instance is still one oriented box in the uniform grid (cell at the median size, large boxes always
  tested), which is the broad phase. An instance whose source is a model (`Mesh`) is then tested by that model's
  triangle tree, placed by the instance's own position, rotation and scale, but only when its box is within reach of the
  eye. Other sources (a generated primitive) are their box, which is their shape. Measured over a 100 x 100 grid of
  10,000 rocks and an 80 s route (about 2,000 tested points): see the test notes in the commit.
- **Moving parts are tested where they rest, grown by how far they can move at that height.** A tree swaying by
  `motion` (ADR-3141/3142) has a tip travel it cannot exceed: `bendLimit` of its height. Its triangles are tested at
  rest and the distance reduced by that travel scaled by `(height up the tree / tree height) ^ bendCurve`, the same
  profile the shader bends by, so a trunk's foot is not widened by the crown's sway. The ceiling is generous (the tree
  preset's is 12 % of the height, and a gust seldom reaches it), which errs towards reporting a branch the wind might
  put in the lens, never towards missing one. Sweeping the sway through time would make the answer depend on the time of
  the check and on wind that the render's own seek reproduces but this tool does not run; a bound does not. A skinned
  character is one box in its pose at the moment of the check (a note says so): its animation moves limbs further than
  any bound short of the clip's whole extent, and a character in a camera's way is better moved by the Auto-director's
  shot than by a route. A model on ADR-360's wind body is tested at rest, with a note.
- **Same API, new fields.** `from`, `to`, `radius`, `ignore` and `maxProblems` keep their meaning; `groundClearance` and
  `headroomClearance` are new. Problems gain kind `overhead` and a `part`; the result gains `minGround` and
  `minHeadroom`; `tested.boxes` is now `tested.obstacles` (what is tested is no longer always a box), with `triangles`.
  A route is still checked as a point (the eye) with `radius` as its size.
- **No shim.** The old whole-model box is gone. `ignore` stays for what the camera is meant to pass through, and the
  scene-authoring skill no longer tells the agent to leave out ground or large models.

## Consequences

- A surface, not a solid: an eye deep inside a closed mesh is far from any triangle. Samples are never more than 0.2 m
  apart and the default radius is 0.3 m, so a route cannot step into a solid without a sample within the radius of its
  shell; with a radius under 0.1 m that guarantee is gone.
- Building the trees costs time on the first check of a scene (a 500,000-triangle ground mesh takes a fraction of a
  second); a check does not keep them between calls, because a scene edit invalidates them and a stale tree is worse
  than a rebuild.
- A ground mesh that is steep, tall, narrow or not upright is an ordinary obstacle, and the eye above it is not measured
  as height above ground: the terrain, or a flatter ground part, is.
- Only `Mesh` scatters get a triangle test; a scatter of a generated tube is its box.
