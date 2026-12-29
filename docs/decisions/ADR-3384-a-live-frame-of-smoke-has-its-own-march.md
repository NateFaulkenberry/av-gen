# ADR-3384: A live frame of smoke has its own march, and a lamp that lights nothing casts no shadow march

- Status: Proposed
- Related: ADR-3383 (the march compiled without what a frame does not use; this adds a second one), ADR-3176 (the placed
  volume and its own self-shadow), ADR-3191 (which volumes shade themselves on a tier), ADR-1344 (lights a ray cannot
  reach), ADR-570 (the environment's self-shadow)
- Code: `shaders/volume.wgsl` (`VOL_AIR_SHADOW`, `VOL_STORMS`, `inScatterAt`), `src/rendering/volume_features.hpp`
  (`volumeMarchFor`), `src/rendering/volume_renderer.{hpp,cpp}` (`ensureMarch`)
- Tests: `tests/unit/test_volume_features.cpp`, `tests/rendering/test_volume_medium_gpu.cpp` (both `[adr3384]`)

## Context

A scene with one placed smoke volume that shades itself, a ground fog and twelve lamps took about 170 ms for the march
at 960x540 on High, and 2.2 s a frame in a render at 3840x2160. The volume's self-shadow is the cause: at each of 48
steps, four more steps through the smoke for each lamp that lights the air. ADR-3383's pipeline is for frames without a
shadow, so this frame got nothing from it. Taking one thing out of the shader at a time showed two kinds of waste:

- the shadow march of a placed volume carried the tornado, vortex and fog functions, though it only ever reads a grid;
- a lamp whose light does not reach the sample still marched its shadow, and the result was multiplied by zero.

## Decision

- **A third pipeline, "smoke"**: every placed medium is a placed volume or a fog, there is at least one volume, and the
  environment's own self-shadow is off (`volumeMarchFor`). Any number of volumes, up to all the slots, shaded or not. It
  turns off two overrides, both `true` by default: `VOL_AIR_SHADOW` and `VOL_STORMS`.
- **Smoke and fog share it.** They are often in one scene. A fourth pipeline for smoke with no fog was measured and
  is not worth it: 31.2 and 32.1 ms against 29.7 and 30.0 for this one, in a scene without a fog.
- **The rest is ADR-3383's.** Live tiers only; compiled behind the frames in the live editor while the general one
  draws; a tornado, a vortex or the environment's self-shadow turned on goes to the general one in the same frame.
- **A lamp that adds nothing is skipped before its shadow march**, in the shader itself, so on every tier. The skipped
  term is exactly zero. A lamp past its range or outside its cone is the usual one.

## Measured

`volume.march` in that scene (one shaded volume, one fog, twelve lamps), two runs each unless marked:

| | before | now |
|---|---|---|
| High, 960x540 | 161 to 174 ms (5 runs) | 40.0, 42.8 |
| High, 640x360 | 63.4 | 22.9 (1 run) |
| Realtime, 960x540 | 47.5 (1 run) | 15.7 (1 run) |

The lamp skip alone, in the general pipeline, took the 640x360 frame to 36.5 ms (1 run), and an offline frame of the
same scene at 160x90 from 108 to 86 ms. 1920x1080 was not measured: the frame was too long to run safely.

- **Offline is byte for byte the same.** 30 frames, before and after: the scene above at three times and with the camera
  moved (three frames each, 160x90), a temple with a ground mist (6 at 320x180), and a cave with light in the air (6 at
  320x180, 6 at 640x360).
- **Live, 478 of 480 frames at High have the same hash.** Two stretches of 240 at 640x360, one with the camera moving.
  In one frame of each, one pixel differs by one level of 255. It repeats, and the lamp skip alone does not do it, so
  it is the smaller program's rounding.
- **Compile, on a cold cache:** 1.7 s in the background, beside 1.9 s for the general one at the start.

## Rejected

- **Marching the shadow only inside the smoke's own box, and only as far as the lamp.** Another quarter off the pass,
  and arguably more right, since smoke behind a lamp shades the light in front of it today. It changes the picture, by
  very little, so it is a separate decision.
- **Fewer shadow steps.** Two instead of four saved under 3 ms more, on top of the one above.
