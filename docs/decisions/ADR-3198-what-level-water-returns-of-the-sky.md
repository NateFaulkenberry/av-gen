# ADR-3198: What level water returns of the sky, and one reflected ray without a dither

- Status: Accepted (2026-12-24), eng/water-reflection. Builds on ADR-099, ADR-1286, ADR-1650, ADR-2020.
- Code: `waterSkyRay` and the two sky lookups in `shaders/water.wgsl`.
- Tests: `tests/rendering/test_water_reflection_gpu.cpp` (`[water-reflection]`).

## Context

A forest stream showed brown patches with hard edges on its ripples. Drawn again on a copy with the default sky, one
thing changed at a time:

- the sky's ground colour made magenta: the patches turn magenta;
- no ripples: no patches;
- no reflection: no patches.

A ripple tilts the surface, and at a low view a small tilt sends the eye's ray below the horizon. The shader looked
that direction up in the environment cube, whose lower half is the sky's ground colour (a brownish grey by default).
Real water does not do this. A ray that leaves level water downward meets the water again and goes back up.

## Decision

**The sky is looked up in the ray mirrored in the horizon.** On level water with the eye above it, the direction's
height is its absolute value, for the environment cube and for the sky mirror (ADR-1650).

- It is continuous. At the horizon the two directions are the same one, so no line is drawn where a ripple crosses it.
- It fades out as a slope becomes a falls (ADR-985's `steep`, 20 to 30 degrees): a falls' face does look down at the
  ground.
- An eye under the water is left alone.
- **The march against the scene keeps the true ray.** What it hits is real geometry, and it is there. Only what falls
  through to the sky changes.

**One reflected ray per pixel has no jitter.** (Its own commit.) The march starts each pixel at its own offset and tilts its
normal by its own amount. Averaged over many rays that hides the steps; with one ray, the default, nothing averages it,
and it is the dither pattern on the water. A lone ray now starts at a fixed offset and keeps the pixel's normal. A fixed
start would show the steps instead, so a lone ray also counts any crossing from in front of the scene to behind it, and
refines it, instead of only landing within a thickness. Two or more rays draw what they drew.

## Consequences

- Every scene with rippled water and a ground colour unlike its horizon changes a little.
- A clear second bounce is not drawn: the mirrored ray does not see what the water it met reflects, only the sky.

- A pale line along a bank stays. On a daylight brook it was traced to the shore foam (`foam`, `foamWidth`): with foam at 0
  it is gone, and with no reflection it stays. It is a look the scene chooses.

## Rejected alternatives

- **Clamping the ray to the horizon.** Everything below it would read one line of the sky, a flat band on each ripple.
- **Fading the reflection out below the horizon.** The patches would turn into the water's own dark colour, with the
  same edges.
- **Changing the default ground colour.** It lights the undersides of everything else in the scene.
