# ADR-3376: A far cascade keeps the shadows of near casters, and a scene cannot lower the number of cascades

Status: accepted. Changes the bias of ADR-034's cascade lookup and what a scene's `shadowCascades` means. Spot and point
lights (ADR-1906) are unchanged.

## Context

In a temple shot a dark shadow behind a column faded in as the camera came nearer. The sun and the column do not move, and
a traced sun shows the shadow there all the time. With more cascades it happened elsewhere, or not visibly.

The lookup kept a surface from shading itself in two ways, and each was enough alone: a depth bias of `2 * (1 + slope)`
texels, and a push along the normal of 1.4 to 4.2 texels. Together they lift the looked-up point by 5 to 12 texels along
the light. In a near cascade a texel is about 1 cm. In the last one it is about 8 cm by design (ADR-112), so everything
that stood less than half a metre in front of the surface cast nothing, until the camera was near enough for the next
cascade. Measured against the traced sun: in the far cascade 7% (a temple) and 28% (a street) of the light came through
where the shadow should be full, and more than half in the part the shot showed.

The scene also asked for two cascades, written once to save time in the editor. A scene's number replaced the quality
level's, so its final renders had two instead of four.

## Decision

1. **The push makes good what the depth bias lacks, and no more** (`cascadePush`): `reach * steepness` texels for the
   filter's reach, less the depth bias, at least one texel, never more than the old push.
2. **A second look for close casters** (`closeCasters`). Any bias steps over what is nearer than itself. This look uses
   about half of it. A lit surface then shades itself, but not by more than half: the texels it meets lie on both sides of
   it. A caster covers the whole filter. So only cover above one half counts, scaled so that it is never more than the
   cover itself; a penumbra keeps its shape. It starts only where one raw depth sample at the middle finds something,
   which on open lit ground it does not. The nearest cascade takes it as well. It was left out there at first, and then a
   shadow that was dark in the second cascade faded as the camera came near enough for the first.

   The lit pass has neither 1 nor 2: the mask pass (ADR-087) takes both at Preview and Realtime. Offline has no mask, so a
   full-size pass of its own (`shadowclose`) takes them, and the lit pass uses the darker of that and its own term, which is
   the old one. See-through surfaces, which no depth prepass draws, keep the old lookup.

   They are kept out of the lit shader by a constant that each including file sets (`kCloseCasters`), not by a value of the
   frame. Skipped code still cost it: with a run-time switch High's picture was the same to the byte, and its lit pass took
   12.6 to 12.8 ms where it had been 12.0 to 12.1. With the constant it takes 12.0 to 12.1 against 11.9 to 12.2, and
   Realtime's lit pass and mask together 8.3 ms against 7.9 to 8.1, about 0.3 more. No pipeline is added to a material.

   **High has no such pass** (`closeCasterShadows` off) and its lookup is as it was, to the byte. High is the level the
   application plays at, it has no mask, and there the whole lookup is in the lit pass. Every form tried was over the limit
   of half a millisecond, all measured with the run-time switch. Lit pass and extra pass together, a temple at 1080p, four
   cascades, one build, runs alternated:

   | Form | ms | More than before |
   |---|---|---|
   | as it was (two holds) | 11.9, 12.3 and 12.4, 12.2, 12.0 | |
   | both looks, the second at half size, read with four samples | 13.6, 13.7 | 1.6 |
   | the same with the old push in the lit pass | 13.4, 13.4 | 1.3 |
   | the same, read with one sample | 13.5, 13.6 | 1.4 |
   | the second look in functions of its own, read with one sample | 13.2, 13.3, 13.4 | 1.2 |

   The extra pass is a quarter of a millisecond of that. Why the lit pass takes the rest is not fully explained. What High
   gives up is small and far: 7 blocks of 20 pixels too light in a frame instead of fewer than 1, in the measure below.
3. **`shadowCascades` is a floor**: the more of the level's number and the scene's, at most four, like
   `shadowResolution` (ADR-1867). What has to be able to lower it, the live quality ladder and Draft, sets
   `QualitySettings::cascadeCeiling`, which holds over the scene's number too.
4. **The preview level has three cascades, not two.** Agents and previews judge a moving picture at that level. Blocks of
   20 pixels more than 5 levels lighter than in the darkest of the runs with two, three and four cascades, mean of 120
   frames of the shot: before 112, 37 and 7 with two, three and four; now 9.5 and 0.8 with three and four. The shadow that
   faded in is there from the first frame. A cascade costs about half a millisecond
   (0.5 to 0.6 at 1080p), at every level: a scene that had asked for two now pays about one more at High.

## Not done

- A far map still cannot show what is smaller than a few of its texels; crossing a split still sharpens such detail.
- The volumetric light's own cascade lookup (`volumetric_light.wgsl`) is unchanged: air has no surface to shade itself.
- `shadowResolution` still holds over the live ladder, as before.

## Tests

`tests/rendering/test_shadow_bias_gpu.cpp`: small casters and lit ground against the sun traced in closed form, near, in
the crossfade and far, and near with a coarse map, for low and high suns, with and without the shadow mask and soft
shadows; a faceted ball with smooth normals does not shade itself; the number of cascades; High's picture is the same to
the byte with both looks spoiled. `tests/unit/test_shadow_cascades.cpp`, `tests/unit/test_interactive_resolution.cpp`:
the floor and the ceiling. `tests/integration/test_scene_lossless.cpp`: a scene's number survives a save with no fog.
`tests/rendering/test_shadow_wide_scene_gpu.cpp`: the rule of ADR-112 is measured with the second look off, since the
look also mends much of what a range that is too long loses, and the shadows stay independent of the world's width with
it on.
