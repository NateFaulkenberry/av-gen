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
