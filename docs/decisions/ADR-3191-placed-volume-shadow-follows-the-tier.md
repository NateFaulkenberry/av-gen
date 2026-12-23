# ADR-3191: A placed volume's shadow march follows the tier, and live shades one volume

Status: accepted

## Context

ADR-3177 gave each placed volume its own self-shadow with a fixed 8-step march toward the light. Measured at 1080p
(offline tier, the volume pass alone): 1 volume 11 ms, 3 volumes 29 ms, 1 shaded 26 ms, 3 shaded 75 ms. Live mode drew the
same march, so three shaded volumes cost a live frame 75 ms with no lever to lower it.

## Decision

- **The steps follow the tier** (`QualitySettings::volumeShadowSteps`): Preview 0, Realtime 2, High 4, Offline 8. The live
  ladder puts a ceiling on it by level (Ultra 8, High 4, Medium 2, Low and Emergency 0), as it does for the other
  levers: it lowers the tier's own value and never raises it.
- **Live shades at most one placed volume** (`QualitySettings::volumeShadowedMax`, 1 at Preview, Realtime and High; 0 =
  every volume at Offline). The rule: among the volumes whose `selfShadow` is on, the one whose centre is nearest the
  camera keeps its shadow, ties going to the lower slot; every other draws unshadowed, exactly as with `selfShadow` 0.
  The choice is made per frame from this frame's camera, so it follows a moving camera.
- **An offline deliverable (a render job) lifts the cap whatever its tier**, so a render shades every volume that asks.
- The fallback is logged once for the count of volumes that wanted a shadow, not per frame.
- A volume's `selfShadow` is still what it asks for; the tier only decides how much of the ask is paid for.

## Consequences

- `VolumeStats::placedShaded` and `placedShadowSteps` say what a frame did. `chooseShadowedVolumes` is the rule, tested
  without a GPU (`tests/unit/test_volume_shadow_tiers.cpp`); a GPU case checks the stats at each tier and with a render job.
- A scene that relies on live shadows on several volumes sees one shaded volume and the rest flat in the editor; the
  render is unchanged.

## Measured (1080p, the volume pass's GPU time from the frame timestamps, ms; `[.perf][adr3176]`, inside a GPU-lock hold)

Before (ADR-3177, offline settings, quiet machine): 1 volume 11, 3 volumes 29, 1 shaded 26, 3 shaded 75.

This run (same machine, but about twice as slow as that baseline: the offline-settings row came out at 36, 82, 60 and
157, so only the ratios below mean anything):

| tier | 1 shaded | 3 volumes, all asking for a shadow |
| --- | --- | --- |
| Offline settings (8 steps, every volume shaded) | 60 | 157 |
| Realtime (2 steps, one volume shaded; half-resolution march) | 19 | 38 |
| High (4 steps, one volume shaded; full-resolution march) | not run | 111 |

At the live Realtime tier three shaded volumes cost about a quarter of the offline settings (38 against 157); the cap and
the steps together take the shadow's cost from `3 x 8` to `1 x 2` steps. The High tier marches at full resolution
(`volumeResolutionScale` 1.0), which is most of its 111, not the shadow. The numbers are GPU timestamps, not wall clock.
