# Volumetric lighting

Light you can see in the air: shafts through a slit roof, a spotlight's cone in haze, coloured beams. A froxel grid
(a 3D grid aligned to the camera) carries the scene's air from the eye out to a distance and lights it with the
scene's own lights and their shadows (ADR-2210).

## Turning it on

```json
"environment": {
  "volumeDensity": 0.02,
  "volumeAnisotropy": 0.5,
  "volumetricLight": { "enabled": true, "distance": 160, "intensity": 1.0 }
}
```

| Control | Parameter | Meaning |
|---|---|---|
| `enabled` | `scene/volumetric/enabled` | the grid carries the air (off by default) |
| `distance` | `scene/volumetric/distance` | metres along the ray the grid carries; the surface fog carries the air beyond, under the same law |
| `intensity` | `scene/volumetric/intensity` | multiplies the light the air scatters (not its density) |
| `region` | `scene/volumetric/region/center`, `.../halfExtent`, `.../edge` | a local volume: the air exists only inside a box or an ellipsoid (below) |
| `cloudDepth` | `scene/volumetric/cloudDepth` | the air behind a cloud is not drawn over it (below; off by default) |

The air itself is the environment's existing controls, unchanged (ADR-2211): `volumeDensity`, the height layer
(`fogHeight`, `fogHeightFalloff`, `fogUpperDensity`, `fogHeightCurve`, `fogGroundFollow`, `fogPooling`),
`horizonDensity`, `volumeScattering`, `volumeAbsorption`, `volumeAnisotropy` (forward scattering: positive values make
air toward a light glow), the noise and `volumeEmission` with `fogColor`. All are ordinary parameters, so routes,
the timeline, OSC and MIDI drive them; nothing is smoothed over time, so an audio flash is in the air on its own
frame (ADR-2212).

## A local volume: the haze as a pocket

By default the air is a height layer: constant below `fogHeight` and unbounded in every horizontal direction, out to
the grid's `distance`. A `region` bounds it to a box or an ellipsoid, so a stage's haze can be a pocket and the floor
beyond it stays clear:

```json
"volumetricLight": {
  "enabled": true, "distance": 160,
  "region": { "shape": "box", "center": [0, 2, 0], "halfExtent": [8, 3, 8], "edge": 2 }
}
```

- `shape` is `"none"` (the unbounded layer, the default), `"box"` (`halfExtent` is half its size per axis) or
  `"ellipsoid"` (`halfExtent` is its semi-axes). It is scene data; `center`, `halfExtent` and `edge` are parameters, so
  a pocket can move and breathe.
- `edge` is the distance in metres, inward from the boundary, over which the air fades to nothing (a smoothstep; 0 is a
  hard edge).
- The region multiplies the density the height layer, noise and horizon growth already give, so the profile still shapes
  the air inside it. Light, shadows, emission and extinction all follow, because they all follow the density.
- The surface fog beyond `distance` carries the unbounded layer, so with a region it is switched off: the air a region
  bounds is the grid's, and the region belongs inside `distance`. The particle fog estimate drops the unbounded air the
  same way (so a particle inside the pocket is not dimmed by it).
- Placed media (fog banks, tornado, vortex) are unaffected; they are still drawn by the march.
- The lab's e07 is the fixture.

## The air and the clouds

The cloud environment is composited before the air, so with the grid on, the air out to `distance` is added over a
cloud as if the cloud were not in front of it, and a cloud lit from behind by a moon glows with air that lies behind it.
`cloudDepth: true` reads the grid at the cloud's own distance where a cloud covers the pixel, in proportion to its
coverage, so the air in front of the cloud is added and the air behind it is not. It is off by default because it
changes pixels wherever cloud is in view; a scene that never names it renders as it did. Pixels with no cloud are
unchanged. The lab's e08 is the fixture.

Not built: cloud and plume occlusion in the directional light's air shadow (moon shafts cut by clouds); the clouds are
not in the shadow atlas, and the air's moon shadow is the surface cascades only.

## Which lights, and which shadows

- Each light lights the air by its `volumetric` strength (0 = not at all).
- A light that `castsShadow` shadows the air through its own shadow views -- the sun's cascades, a spot's map, a point
  light's cube (ADR-2214). Set `volumetricShadow: false` on a light to keep its shadow on surfaces only.
- The clustered local lights (beyond the eight frame lights) light the air by `volumeLocalLights`, unshadowed for now.
- A shaft ends where the shadows end: past the shadowed range (`environment.shadowRange`, about 77 m when not set) the
  air is unshadowed.

## Quality

The tier sets the sampling, never the look (ADR-2213): 80x45x32 froxels at Preview, 160x90x64 at Realtime, 240x135x128
at High and Offline; two fixed samples a froxel at Realtime and High, four offline, and the same 2x2 shadow tap at
every tier. Measured at 1080p on an M2 Max,
the grid costs well under a millisecond at Realtime.

## Limits (B1)

- Placed media (fog banks, tornado, vortex) are still drawn by the march, and do not yet block the grid's light.
- A scene whose air names a density field (or a colour field with emission) keeps its air in the march; volumetric
  lighting says so in the log and in the render stats rather than drawing something different.
- Shadowed local lights, the live-ladder levers and the Draft view's treatment arrive in later phases. A placed fog bank
  does not yet feed the grid; a region bounds the environment's own air only.
- The lab: `examples/labs/volumetric/` (environments e01 light shafts, e02 dense atmosphere, e06 coloured scattering;
  cases 101, 102, 201, 601). Regenerate with `python3 examples/labs/volumetric/build.py`.

## Measuring the cost

Compute timestamps are unwritten on the Dawn/Metal path, so the grid's own passes read 0 ms in the GPU timeline.
`AVGEN_VOLUMETRIC_REPEAT=n` (diagnostic only; 1..64; ignored, with a warning, at the Offline tier, so a final
render never carries it) encodes inject and integrate n times a frame with an identical
result, so their cost is `(GPU frame at n - GPU frame at 1) / (n - 1)`. The apply's cost is the
`volume.composite` render pass, which is timed.
