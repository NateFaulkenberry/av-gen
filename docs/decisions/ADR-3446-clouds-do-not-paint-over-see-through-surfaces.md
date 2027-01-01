# ADR-3446: clouds do not paint over see-through surfaces in front of them

Status: Accepted

## Context

A blended mesh writes no depth (the depth prepass draws the opaque list only). The cloud march is cut against that
depth and composited over the finished frame, so a waterfall with only sky behind it was covered by cloud far beyond
it, and ended in a hard line along the silhouette of the rock behind. It showed in films as in stills.

## Decision

When clouds are active and the frame has blended meshes, the renderer makes a see-through layer: a depth-only pass of
those meshes into its own buffer (their nearest view distance, of every covering fragment: the ordinary depth pass
dithers a blended surface by its opacity, which left a lattice of pixels with no distance and the cloud painted on them), and the same lit draws over nothing against the opaque
depth (their own colour W, premultiplied, and coverage a). The composite uses them: with f = 0 where the cloud
(premultiplied C, alpha) is in front of the surface and 1 where it is behind, the frame F becomes
`C (1 - f a) + f alpha W + (1 - alpha) F`. For f = 1 that is exactly the surface over (cloud over what is behind it);
for f = 0 it is the old composite; f is a smooth step over 0.9 to 1.1 times the surface's distance.

Without clouds, or without a blended mesh in view, nothing is recorded and the frame is as before.
`AVGEN_NO_CLOUD_SEETHROUGH=1` is the measurement arm.

## Checked

The GPU test compares the picture per pixel with a reference built from the engine's own renders (water over the scene
without clouds, clouds without the water, and the cloud in front of the water from opaque black and white stand-ins).
Cloud behind: 0.09 levels at most, against 54 before. Cloud in front: 2.7 at most, the same as before. On the private
view the same reference gives a mean of 0.05 levels and 99 % within 0.6 (before: 5.4 and 55); about one see-through
pixel in twenty, where foliage behind the water hides the background, could not be checked that way.

## Limits

- The march gives one distance per pixel (weighted by transmittance), so a cloud that wraps a surface, partly in front
  and partly behind, is placed at one side or blended, not split.
- The distance is the nearest blended triangle's whose base and texture alpha is above zero. A surface shader that
  draws coverage where those are zero has no distance there.
- Only blended meshes are in the layer. Particles (mist, spray), ribbons, contact specks, the water style's surfaces,
  and refracting glass also write no depth and are still covered by cloud behind them where no opaque geometry is
  nearer. Fog volumes are composited after and are unchanged.

## Cost

A private view with about 170,000 see-through pixels (large waterfalls), 1920x1080, on the development Mac while other
work shared it; with the layer off (`AVGEN_NO_CLOUD_SEETHROUGH=1`) and on, alternating, twice each.

| | off | on |
|---|---|---|
| live profile, headless, High: GPU median, ms | 32.6, 33.1 | 36.4, 36.4 |
| of which the `clouds` passes, ms | 6.4, 6.3 | 10.8, 10.7 |
| offline render, 61 frames: GPU mean without the slowest, ms | 75, 79 | 82, 82 |

So about 3.5 ms a frame live on that shot, and nothing without clouds or without a blended mesh in view. To lower it:
draw the layer at the march's half size (a quarter of the pixels; softer water edges against cloud), take its colour
from the ordinary blended draw through a second target instead of drawing it again, or read its depth in the composite
instead of a linearising pass of its own. None of these is done or measured.
