# ADR-3144: The procedural sky eases to its ground below the horizon

Status: accepted

## Context

The procedural sky blended from the horizon colour to the ground colour over `smoothstep(-0.03, 0.03, y)`, about 3.4
degrees. The default horizon is a hazy grey-blue (0.30, 0.34, 0.42) and the default ground a near-black (0.045), so
every scene read an "edge of the world" line at the horizon. A night scene made by setting a dark navy zenith made it
worse: the zenith went dark, the horizon haze stayed bright, and the ground (0.045) was brighter than a dark sky's own
horizon. An agent that sets the dome's top and horizon got a lower hemisphere that did not follow.

Reproduced with an empty scene, level camera, 256 x 256: the steepest row-to-row luminance change across the horizon
was 9.8 levels, and with a dark horizon the lower hemisphere's brightest row was 58 against the horizon's 57.

## Decision

Below the horizon the sky eases to its ground over 0.30 of sin(elevation) (about 17 degrees), smoothstep from the horizon
colour, and the ground colour is scaled so its luminance never exceeds the horizon colour's. The sun disc still cuts at
the old narrow band. One rule, in `scene/sky.cpp` `skyRadiance` and its three shader copies (`environment.wgsl`,
`sky_background.wgsl`, `shell_fx.wgsl`), so the cube, the live background, the fog's sky map and path tracing agree.

A fix in the renderer rather than in what a tool sets: it covers every scene, including ones made by hand or by older
agents, and needs no new parameter.

## Consequences

- Straight down is still exactly the authored ground (default skies), so reflections of the ground keep their colour;
  only the band 0 to 17 degrees below the horizon is lighter than before.
- A ground deliberately brighter than its horizon (snow under a dim sky) is dimmed to the horizon's luminance.
- `tests/rendering/test_sky_horizon_gpu.cpp` pins the fade and the dark lower hemisphere.
