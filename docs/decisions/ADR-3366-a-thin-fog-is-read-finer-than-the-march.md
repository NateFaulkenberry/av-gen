# ADR-3366: A fog too thin for the march's step is read finer than the step

- Status: Proposed (one project's look changes; waiting for the owner)
- Related: ADR-710 (steps go where the media are), ADR-718 (the flow's band-limit), ADR-461 (the jitter), ADR-143 and
  ADR-2212 (no temporal accumulation)
- Code: `shaders/fog.wgsl` (`fogShapeBase`, `fogCellSamples`, `fogCellAt`, `fogColourKeys`), `shaders/volume.wgsl`
  (`fs_volume`, `mediumGlowAt`), CPU twins in `src/world/fog_field.cpp`
- Tests: `tests/unit/test_fog_cell.cpp`, `tests/rendering/test_volume_temporal_gpu.cpp` ("a thin mist seen from far off
  does not shimmer"), `tests/rendering/test_fog_parity_gpu.cpp` (the `[cell]` case)

## Context

Ground mist 3 m deep, seen from about 50 m up, shimmered while the camera moved, worst at the Preview tier. The scene
marches 12 steps; Preview halves them, and with the environment's air on a step is 5 to 7 m long. The mist's dense layer
is about 2 m thick. One jittered sample a step either hit the layer or missed it, and the jitter changes every frame. With
the jitter off the same miss stays put and draws hard stripes.

## Decision

Where a step is too long to resolve a fog's shape, the march reads the shape several times inside the step.

- `fogCellSamples` counts how many of the shape's features the step crosses along its own direction. At one or fewer the
  march takes its single sample, exactly as before.
- Otherwise `fogCellAt` reads the analytic part of the field, which has no noise in it, 2 to 16 times over the part of the
  step inside the fog's bound. The flow, the detail and the light are read once, at the fog's centre of density in the
  step. The flow keeps ADR-718's band-limit against the march's own step.
- The emission's colour depends on the density, so its two keys are averaged over the fog in the step. Reading them at the
  mean density lost the bright accent and made the mist 8% too dark at Preview.

There is no history. A pixel is a function of the ray, the second and the march's existing jitter, so play, a scrub and a
render of the same tier still agree.

Not taken: turning the jitter down (stripes); more steps for the whole march (every step also pays for noise and light);
accumulation over frames (ADR-143, ADR-2212).

## Measured

One project at 1080p, camera about 45 m up. Flicker is the mean change of a pixel against its two neighbours in time, in
8-bit levels, over the mist's pixels. The same pixels with the mist off read 1.4 to 1.5.

| Tier, camera | Before | After | Mist brightness, before and after |
|---|---|---|---|
| Preview, still | 10.22 | 0.89 | 46.1, 46.3 |
| Preview, moving | 9.87 | 1.38 | 44.0, 44.4 |
| Realtime, still | 2.08 | 0.82 | 44.7, 46.0 |
| Realtime, moving | 2.44 | 1.29 | 43.6, 44.3 |

In the GPU test the mist's brightness is within 1.8% of a 256-step march at Preview and 0.3% at Realtime.

A camera low inside the mist sees almost no change, because its rays cross few of the shape's features in a step. An
offline render of the project's own camera is identical, to the hash.
