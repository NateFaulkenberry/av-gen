"""Neon Dreams' air (115 Stage D): a moonlit height-layer haze, lit by the volumetric light grid.

The owner kept the stage's drawn beams (the cloud beams and their routes stay as nd_band makes them), so the haze has
a quieter job: a thin layer of air under the town's decks that the moon lights, giving the Garden and the stage depth.

- The layer is the environment's height fog: dense below 124 m (the stage deck is at 122.6 m), thinning above it to
  the old aerial-perspective density (0.004 x 0.075 = 0.0003/m), so the far works keep their aerial perspective.
- It scatters and barely absorbs: unlit air stays invisible; the moon's light in it is the look.
- Only the moon scatters with its cone and shadow (strength 0.45, judged against 0.3 and 0.6: 0.6 starts to wash the
  20 s establishing shot, 0.3 does not read). Local lights do not glow in it (`volumeLocalLights` 0: the Quay lamps'
  halos are cut), and no band spot is moved into the first eight light slots (the six Quay lamps keep theirs).
- With the grid carrying the air and no placed medium, the renderer skips its separate fog march, so the frame is
  ~29 ms cheaper at 1080p offline than the old air (three interleaved rounds).
"""
from __future__ import annotations

HAZE = {
    "volumeDensity": 0.004, "volumeScattering": 1.0, "volumeAbsorption": 0.1, "volumeAnisotropy": 0.55,
    "fogHeight": 124.0, "fogHeightFalloff": 0.16, "fogUpperDensity": 0.075, "fogHeightCurve": 0.0,
    "volumeLocalLights": 0.0, "shadowRange": 160.0,
}
GRID = {"enabled": True, "distance": 180.0, "intensity": 1.0}
MOON_VOLUMETRIC = 0.45


def apply(env, lights):
    """The haze into the scene's environment; the moon key scatters in it."""
    env.update(HAZE)
    env["volumetricLight"] = dict(GRID)
    for light in lights:
        if light["name"] == "moon":
            light["volumetric"] = MOON_VOLUMETRIC
