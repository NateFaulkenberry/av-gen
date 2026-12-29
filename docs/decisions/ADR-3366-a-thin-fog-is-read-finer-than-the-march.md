# ADR-3366: A fog that changes within the march's step is read finer than the step

- Status: Accepted (the look approved on an offline clip)
- Related: ADR-710 (steps go where the media are), ADR-718 (the flow's band-limit), ADR-461 (the jitter), ADR-143 and
  ADR-2212 (no temporal accumulation)
- Code: `shaders/fog.wgsl` (`fogShapeBase`, `fogCellSamples`, `fogCellDensest`, `fogCellAt`, `fogColourKeys`),
  `shaders/volume.wgsl` (`fs_volume`, `mediumGlowAt`), CPU twins in `src/world/fog_field.cpp`
- Tests: `tests/unit/test_fog_cell.cpp`, `tests/rendering/test_volume_temporal_gpu.cpp` ("a thin mist seen from far off
  does not shimmer", "a thin mist seen from inside it does not flicker"), `tests/rendering/test_fog_parity_gpu.cpp`
  (the `[cell]` case)

## Context

Ground mist 3 m deep flickered as fine grain, worst at the Preview tier. The march takes one sample a step at a jittered
point that changes every frame. That is right only where the fog does not change within a step, and two things broke it:

- **Its shape, from far off.** The scene marches 12 steps and Preview halves them. From about 50 m up a step is 5 to 7 m
  long and the mist's dense layer about 2 m thick, so a sample hits the layer or misses it. With the jitter off the same
  miss stays put and draws hard stripes.
- **Its detail, from inside.** From 2 m up the steps are short enough for the shape. But the flow moves the point the
  detail is read at by up to half a semi-axis, so neighbouring points on a ray read the detail metres apart.

The first version of this fix handled only the shape. It read the flow and the detail once a step and left the second
case as it was. That was missed because flicker was averaged over the whole picture, where the bare ground hides it.

## Decision

The march reads a step through a fog as a **cell**.

- The shape and the detail are read 1 to 16 times inside the step (`fogCellSamples`): as often as the path, bent by the
  flow, crosses half a feature of the shape or half a cell of the detail. A step the fog must be faint in is read less, and
  one it cannot be seen in is skipped. `fogCellDensest` is that bound, and it holds wherever the flow takes the fog.
- The flow is the dear part, and ADR-718 already makes it smooth at the step. It is read once, in the step's middle and
  never at the jittered point, and is a straight line across the step, sloped as it changed from the last step's middle.
- A march under 10 steps takes twice as many on a ray through a fog with a flow. At six steps the band-limit leaves none
  of the flow, and the mist lay in different places at Preview and Realtime.
- The light is read at the fog's centre of density in the step. The colour's two keys are averaged over the fog in it,
  because reading them at the mean density lost the bright accent and made the mist 8% too dark at Preview.
- A fog with neither flow nor detail is still left to the march's single sample where a step resolves its shape.

There is no history. A pixel is a function of the ray, the second and the march's existing jitter, so play, a scrub and a
render of the same tier still agree.

Not taken:

- Turning the jitter down: it swaps the grain for stripes.
- More steps for the whole march: every step also pays for light.
- Accumulation over frames: ADR-143, ADR-2212.
- The flow read at both ends of a step: slightly nearer the reference (rms 2.40 against 2.55), and about 3 ms more.
- The flow at the middle with no slope: it drew false pale streaks along the ground (rms 3.31).

## Measured

One project at 1080p. Flicker is the mean change of a pixel, blurred over 5 pixels, against its two neighbours in time, in
8-bit levels, with the film grain on.

Camera 2 m up, held, Preview, by patch of ground:

| Patch | Before | After | No mist |
|---|---|---|---|
| Left | 1.87 | 0.28 | 0.33 |
| Centre | 1.42 | 0.35 | 0.41 |
| Right | 1.51 | 0.38 | 0.42 |

"Before" is the first version of this fix, which does nothing here.

Against a 64-step march, a wisp of mist in this view stands 15 to 25% too strong. It is in the same place.

`volume.march` at Realtime went from 13.7 to 15.0 ms on that view, and from 12.1 to 11.6 ms from 45 m up.

At the Offline tier, 1080p, a frame of that view takes about a second; `volume.march` is 261 ms of it on average.

Not measured: the cost at Preview, the cost of a plain fog, and whether a scene whose fog has neither flow nor detail
draws the same bytes as before. The code keeps the old read for such a fog; no render has been compared.

## Known limit

In one dark corner, where a thin sunlit mist lies before unlit stairs, Preview draws soft bands that hold for some frames
and jump, and Realtime draws fainter ones that move with the scene. The step count is what matters: on the same
quarter-size buffer 24 steps remove most of it and 64 all of it, and Offline, at 32 steps and full size, does not show it.
The upsample's depth weights, the jitter, the environment's air and the local lights make no difference. Why the bands
follow the stairs is not fully explained: placing the steps from a smoothed surface distance only softened them.
It is accepted as it is. 24 steps at Preview made a whole frame about 5 ms dearer in a rough comparison.
