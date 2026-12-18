# ADR-2901: The Sequence panel's track rows scroll in a viewport under fixed lanes

Status: accepted

## Context

The strip drew every actor lane and every cue each frame and grew as tall as the cast; with hundreds of actors the
ruler scrolled out of view with the panel and the frame paid for rows nobody could see.

## Decision

The ruler, the marker row and the fixed lanes (sections, audio, shots, overlays) keep their place; the overlay lane
moves above the tracks. The track rows (group headers and actor lanes, one lane high each) sit in a viewport of their
own (`StripLanes::trackView`, `rowScroll`) that fills the rest of the panel, never fewer than three rows. The wheel over
the rows scrolls them (and not the panel); a thin thumb on the right edge drags them; a row drag near the viewport's
edge scrolls it. Only the rows in view are drawn, clipped to the viewport, and every hit test reads the same
`rowTop`/`rowAt` arithmetic in `ui_logic.hpp`.

## Consequences

Frame cost no longer grows with the cast. A panel too short for the fixed lanes still compresses and scrolls as before.
