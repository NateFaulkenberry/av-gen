# ADR-2894: Clicking an outline row frames the object centred and from above; a note's pick ray ignores spheres behind the camera

Status: accepted

## Context

A click on an outline row glided the camera to the object but kept its heading and height, so a camera under a deck stayed under it. Separately, a note made in the picture anchored at the camera, 502 m from the object it named: the pick tested each node's bounding sphere against the whole line through the camera, and a small sphere behind the camera was "hit" and clamped to t = 0.

## Decision

`frameObject` frames the node's bounds centred, at the distance the bounds radius and the lens give, from 15 degrees above, on the object's own front (its rotation's +Z, when it is turned) else the camera's current side of it, and never below the object's base. Lights and cameras use a small fixed box. The viewport click, the outline row, the note's pin and Frame use it; Frame All keeps `frameSphere`. `raySphereEntry` treats the pick ray as a half line: a sphere wholly behind the origin is not hit. `inspect.outline-click-frames-cleanly` starts under the object.
