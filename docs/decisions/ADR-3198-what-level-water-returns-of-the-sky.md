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

## The ADR-2021 test's claim

ADR-2021's three reflection controls had a test that said that at their defaults the picture was the older shader's, byte
for byte. After the lone-ray change it failed on every run (8 of 8, and 81 of 81 with new renderers each time): one pixel,
one channel, 0.30444 against 0.30420, one step of the half floats the frame is stored in.

The claim was already slightly untrue. The test looked at one moment. Over 60 moments of the same view, with `skyMirror` 0:

| Water shader | Moments that differ | Pixels in total (45,056 a frame) |
|---|---|---|
| before this decision | 1 of 60 | 1 |
| the mirrored sky ray alone | 1 of 60 | 1 |
| the lone ray's fixed start alone | 11 of 60 | 12 |
| both | 11 of 60 | 12 |

No difference was larger than one step, `skyMirror` 1 had none, and the same shader in two renderers always matched. At
their defaults the controls only multiply by one. That the two shaders still round a few sums differently is measured.
That the compiler groups the arithmetic differently in each is the likely reason, inferred and not checked in the
compiled code.

So the test now states what holds, over 20 moments at each `skyMirror` setting: no more than 3 pixels of a frame differ, and
no channel by more than one step. Five deliberate mistakes have to break that rule, each at one of the settings at least:
the march's tint 1% and 0.2% off, the mirror's tint 1% off, the blur 2% off, and an edge fade of 0.062 for 0.06. The controls
off their defaults still have to reach the picture.

This is not ADR-1563's rare noise, where the same shader draws a few pixels differently now and then.

## Rejected alternatives

- **Clamping the ray to the horizon.** Everything below it would read one line of the sky, a flat band on each ripple.
- **Fading the reflection out below the horizon.** The patches would turn into the water's own dark colour, with the
  same edges.
- **Changing the default ground colour.** It lights the undersides of everything else in the scene.
