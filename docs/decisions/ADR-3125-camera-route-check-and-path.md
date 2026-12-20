# ADR-3125: A camera route is built from points and checked against the scene

Status: accepted

## Context

The camera could be keyed point by point (`sequencer.add_keyframe`) or cut by the Auto-director, and the only collision
it knew was the ground floor `followClearance` keeps (ADR-911): trunks and rocks were left out on purpose, because a
camera that squeezes between scattered instances and is pushed around by them pops. That choice stands for a *live*
camera. A minute-long authored move through a forest is a different case: nothing pushes it, so it has to be right
before it is rendered, and an agent had no way to build a smooth path from a list of places nor to ask whether it
touches anything. A render shows a trunk in the lens only after the render has been paid for.

## Decision

- **`camera.set_path`** takes control points (`position`, and optionally `time`, `hold`, `lookAt`) and writes ordinary
  linear keys on `camera/position` and `camera/target`, every 0.2 s by default. Every existing tool, render and
  Sequence panel sees a keyed camera; there is no new camera type to keep in step.
  - The curve is a centripetal Catmull-Rom spline through the points: it passes through each, does not loop or overshoot
    between uneven neighbours, and is continuous in direction.
  - Time is worked out per stretch between *stops* (the two ends and every held point). A stretch is flown at constant
    speed (`speed`, metres per second) or, with `ease`, a trapezoid whose speed ramps up and down over `easeSeconds` and
    never jumps. Pinned `time`s between stops are honoured piecewise at constant speed; a pin inside an eased stretch is
    refused, because it cannot be honoured without a speed jump. `constantSpeed: false` gives each control span an equal
    share of time instead.
  - **The camera looks where it travels** (the owner's camera direction rule): the aim is the path `lookAheadMetres`
    (8) further on, past the end along the last tangent. A point's `lookAt` turns the view to it; between points the aim
    blends with a smoothstep. A hold keeps the aim of the point it stands at.
  - It replaces any keys on those two targets, switches the camera to free mode (the keys are ignored otherwise), and
    is refused while the installed cinematic sequence owns the camera. One undo step. The answer names the start, end,
    length and when each point is reached, never the keys.
- **`camera.check_route`** reads the keys back as the timeline plays them (the base value with each enabled track
  applied) between `from` and `to`, and tests the eye against:
  - **oriented boxes**: one per visible model part and one per instance of every procedural or scatter layer (the CPU
    instance records the renderer uploads), each the source's own bounding box turned by the instance's rotation and
    stretched by its scale. A box is exact for a trunk or a rock and generous for a crown; the check errs towards
    reporting a branch, never towards missing a trunk. Layers made only of foliage are named in `ignore`.
  - **the surface** (ground and water) under the eye, from the terrain query, when the scene has terrain.
  - A uniform grid over the boxes (cell = median box size, at least 2 m; boxes spanning more than 64 cells are tested
    on every query) answers "what is within r" from the few cells around the point, so a sample costs the same in a
    hundred thousand trunks as in a hundred. A bounding-volume tree was weighed and not needed: the queries are point
    queries over roughly uniform sizes, which a grid answers in a handful of lookups, and a grid is far simpler to keep
    deterministic.
  - Samples are every 0.05 s and never more than 0.2 m apart in space, so a thin trunk cannot fall between two samples
    of a fast move.
  - The answer is compact: the first `maxProblems` (10, at most 50) by time, one per thing touched with the span, what
    it is, the closest approach (negative is inside) and where; the count of all; and `minClearance`, the least room the
    whole route had, so a clear route says how tight it was. GPU-generated layers are not checked and are named in
    `notes`.
  - Pure and deterministic: ties go to the lower index, problems are sorted by time, kind, layer and instance.
- The scene-authoring skill gets a section on the loop: build the route, check it, move the points or raise the clearance,
  check again, then look at a few frames.

## Consequences

- `followClearance` and the live camera are unchanged.
- A route that is `clear` is clear of boxes and ground only; it is not a view check. The skill says so.
- A tree with a wide crown reports hits the viewer would call fine; `ignore` and a smaller `radius` are the controls.
  A tighter trunk shape would need the model's own geometry and was left out.
- The check does not include modulation routes on the camera or a follow rig: it is the keyed move.
