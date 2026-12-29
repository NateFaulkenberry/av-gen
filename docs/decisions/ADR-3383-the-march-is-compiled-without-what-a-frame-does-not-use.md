# ADR-3383: The volumetric march is compiled without what a live frame does not use

- Status: Proposed
- Related: ADR-1815 (the lit shader's specialisation, the same idea), ADR-1805 (pipelines that compile behind the
  frames), ADR-570 and ADR-3176 (the self-shadow march), ADR-562 (the kinds of medium), ADR-3366 (a fog read finer than
  the step)
- Code: `shaders/volume.wgsl` (`VOL_SELF_SHADOW`, `VOL_KINDS`), `src/rendering/volume_features.hpp`,
  `src/rendering/volume_renderer.{hpp,cpp}` (`ensurePlainMarch`), `src/rendering/render_quality.hpp`
  (`volumeSpecialised`), `src/rendering/scene_renderer.cpp` (the deferral)
- Tests: `tests/unit/test_volume_features.cpp`, `tests/rendering/test_fog_self_shadow_gpu.cpp` (both `[adr3383]`)

## Context

ADR-3366 added 3 ms to the march at High on a temple scene with one ground mist: 27 to 30 ms at 1080p. The first ideas
were to read the fog less often on the live tiers. Measuring what the pass spends its time on showed something else.
With one thing at a time removed from the shader (`volume.march`, 1080p, High, 20 s; runs repeat within 0.2 ms):

| Shader | ms |
|---|---|
| before ADR-3366 | 27.0 |
| as it was | 30.0 |
| the self-shadow march compiled out | 13.1 |
| that, and every medium that is not a fog compiled out | 10.3 |

The scene uses neither. Self-shadow was off and its function returned 1 from its first branch; its one medium is a fog.
But their code, and the registers it needs, were held through every step of the loop. ADR-1815 found the same in the
lit shader. Reading the fog less often would have saved almost nothing: capping a step at 6 reads instead of 16, or
leaving the detail out, moved the pass by 0.1 ms.

## Decision

- **Two override constants**, `true` by default: `VOL_SELF_SHADOW` and `VOL_KINDS`. A pipeline that sets neither is the
  shader as written.
- **One more pipeline, with both off**, for a frame that needs neither: no self-shadow steps for the air or for a placed
  volume, and every placed medium a fog, or none (`volumeFeatures`). The rule tests the numbers the shader's own
  branches test. One pipeline and not one for each combination: a frame with either takes the general one.
- **The live tiers only.** Offline keeps the general pipeline (`QualitySettings::volumeSpecialised`). A shorter program
  may round the last bit another way, and an offline picture does not move.
- **It never makes a frame wait.** In the live editor it compiles in the background and the general one, which is always
  there, draws until it lands. Turning a shadow or a tornado on goes to the general one in the same frame. Elsewhere the
  first frame that can take it waits for it, so which one drew a frame never depends on a clock.

## Measured

`volume.march`, 1080p, along the same scene's camera journey. The last column is a shader with the same two parts taken
out by hand, one run each but at 20 s and at Realtime; the built program took 10.6 ms at 20 s.

| | before ADR-3366 | before this | now |
|---|---|---|---|
| High, 5 s | 26.5 ms | 29.3 | 10.1 |
| High, 20 s | 27.0 | 30.0 | 10.3 |
| High, 35 s | 28.3 | 31.7 | 10.8 |
| High, 50 s | 28.3 | 31.6 | 10.8 |
| Realtime, 20 s | 7.2 | 8.0 | 2.8 |

- **The picture did not move.** 240 frames at High, with the camera moving 2 m above the ground, have the same hash from
  either pipeline, and so have 90 at Realtime and 90 at Preview. So has one offline frame from each of two views, before and after the change.
- **Compile, on a cold cache:** 1.5 s in the background, beside 2.0 s for the general one at the start.

What is left at High, from the same trial of taking one thing out: the light in the air about 3.5 ms, the fog itself
about 2.6 ms.

## Rejected

- **Fewer reads of the fog on the live tiers.** See above: nothing to gain, and it risks the grain ADR-3366 removed.
- **A cheaper lattice hash**, taking the multiplications a noise cell's corners share once. It gives the same integers
  and took 30.0 ms to 22.3 in the general pipeline, but only 0.3 ms off the one above, and it moved one pixel of an
  offline frame by one level.
