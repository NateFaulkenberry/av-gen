# ADR-3447: A small picture is not blown up to fill the result viewer

Status: accepted. Amends ADR-2360.

## Context

The owner: small pictures in the review panel are scaled to the panel and look pixelated. The viewer's fit enlarged any result
until it filled its pane, so a 160x90 check covered the whole panel.

## Decision

- Fit never draws a picture or clip larger than its own size in screen points (its file's size, not the size of the viewer
  cache's copy). A bigger one is shrunk to the pane as before. It is centred, on a whole screen pixel.
- Compared results (wipe, side by side, flip) of one shape are both laid out at the larger one's size, so they line up.
  Different shapes are each laid out at their own.
- A clip's size is used from the moment the file is open, before its first frame.
- Key 1 and "Actual size" mean one source pixel to one screen pixel, also where a point is two screen pixels. For a small
  picture on such a screen that is half its fitted size, so the zoom may go under 100% there. The wheel goes on from where
  it is and does not zoom out below the fitted size otherwise.

Zoom, pan, notes, drawings, the wipe divider and hit tests use the one image rectangle, as before.

## Consequences

A small result has empty room around it. Zooming in (wheel) enlarges it, smoothed. Result cards' thumbnails still fill their
card.
