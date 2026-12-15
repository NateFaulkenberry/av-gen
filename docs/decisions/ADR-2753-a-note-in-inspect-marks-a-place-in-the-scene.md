# ADR-2753: A note made in Inspect marks a place in the scene

Status: accepted

## Context

Notes were marks on a picture: a normalised point or box on the viewport (or on a result), with the node under it. In
Inspect the viewpoint is free, so a mark on the screen stopped meaning anything the moment the camera moved, and
nothing could say "this part of this object".

## Decision

- A pin made with the Note tool in the Inspect viewport carries a **world anchor** (`anchor.world`, three numbers in
  the journal's note record, optional) and the object it was made on (`node`, as before). The point is where the pick
  ray first meets the smallest object under the pointer, or a point on that ray at the viewpoint's own distance when
  nothing is there. A box marks its centre.
- A scene note is drawn in the Inspect viewport where its world point is on the picture now (nothing when it is behind
  the camera or outside the picture), so it follows the scene as the camera moves. Clicking the pin, or the note's row
  in the list, selects it and glides the viewport camera to frame the object (or the point).
- Clean view hides every note mark in the viewport.
- The model is the existing one: `world` is an optional field of the note and the draft, the journal reads and writes
  it, and the revision briefing tells the agent the world position (and that it is not tied to any camera). A note
  without it is exactly what it was.
- A scene note is not drawn on Create's or Edit's pictures (they have no free viewpoint to place it with); it is listed
  everywhere notes are listed.

## Consequences

Notes made in Inspect reach the assistant as places in the scene, not as screen coordinates of whichever camera the
person happened to be flying.
