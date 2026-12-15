# ADR-2750: Inspect focuses with a glide, flies on the arrow keys, and keeps its own free camera

Status: accepted

## Context

In Inspect, clicking an outline row or an object did not bring it into focus (only a double-click framed, and a
viewport click did not), the viewport followed the project's shot camera (a project with `camera/orbitSpeed` set
turned the Inspect view), and moving a panel onto the viewport tabbed the viewport away so the picture stopped.

## Decision

- A click on an outline row, light, camera or object selects it and glides the viewport camera to frame it
  (0.45 s, eased). F and Shift+F use the same glide. Any drag, wheel or key movement cancels a glide.
- Up/Down/Left/Right fly, Q/E go down/up, Shift is faster and Alt slower, only while the pointer is over the
  viewport or it has focus and no text field, popup or active item wants keys. The wheel dollies over the viewport.
- A project opens on the free viewpoint, so an orbiting shot camera does not turn Inspect; the shot camera is seen
  through "Look through it", and Escape returns to the free viewpoint.
- The viewport node takes no panels over it (they split beside it) and a panel already sharing it is sent to the
  bottom group, so the picture cannot be tabbed away.
- The selection outline is drawn 2.6 px wide.

## Consequences

Arrow keys no longer step the playhead while the pointer is over the Inspect viewport.
