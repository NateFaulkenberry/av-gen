# ADR-3446: clouds do not paint over see-through surfaces in front of them

Status: Accepted

## Context

A blended mesh writes no depth (the depth prepass draws the opaque list only). The cloud march is cut against that
depth and composited over the finished frame, so a waterfall with only sky behind it was covered by cloud far beyond
it, and ended in a hard line along the silhouette of the rock behind. It showed in films as in stills.

## Decision

When clouds are active and the frame has blended meshes, the renderer makes a see-through layer: a depth-only pass of
those meshes into its own buffer (their nearest view distance, of every covering fragment: the ordinary depth pass
dithers a blended surface by its opacity, which left a lattice of pixels with no distance and the cloud painted on them), and the lit draws over nothing against the opaque
depth (their own colour W, premultiplied, and coverage a). The composite uses them: with f = 0 where the cloud
(premultiplied C, alpha) is in front of the surface and 1 where it is behind, the frame F without those meshes becomes
`C (1 - f a) + W (1 - alpha + f alpha) + (1 - alpha)(1 - a) F`. For f = 1 that is the surface over (cloud over what is
behind it); for f = 0 it is cloud over (surface over what is behind it); f is a smooth step over 0.9 to 1.1 times the
surface's distance.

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

A private view with about 170,000 see-through pixels (large waterfalls), 1920x1080, on the development Mac, with the
layer off (`AVGEN_NO_CLOUD_SEETHROUGH=1`) and on, alternating, twice each.

The first version drew the blended meshes twice, in the scene pass and again for the layer, and cost about 3.5 ms a
frame at High. Now they are shaded once: when the layer is made the scene pass leaves them out, and the cloud composite
lays the clouds and the layer over the frame together (if the clouds draw nothing that frame, the layer is laid over by
itself). Offline frames of the view differ from the first version's by 0.003 levels in the mean and nowhere by more
than 8.

| live profile, headless, GPU median, ms | off | on |
|---|---|---|
| High | 40.07, 39.96 | 40.57, 39.96 |
| Realtime | 31.76, 32.33 | 32.29, 32.16 |

So about 0.2 ms a frame on that shot, and nothing without clouds or without a blended mesh in view. The pass labels
move: about 4.8 ms of the see-through shading is booked under `clouds` instead of under the scene pass.
