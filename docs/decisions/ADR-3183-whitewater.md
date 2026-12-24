# ADR-3183: Whitewater: the foam a current makes against what stands in it, and on fast water

- Status: Accepted (2026-12-22), eng/water-step2. Builds on ADR-3182, ADR-099 (the shoreline foam), ADR-914.
- Code: the `whitewater (ADR-3183)` blocks of `shaders/water.wgsl` (`whitewaterBlockedWithin`, `whitewaterBlocked`,
  `whitewaterAt`), `WaterSettings::whitewater` and `wakeLength`, the uniform packing in
  `src/rendering/water_renderer.cpp`, `QualitySettings::waterWhitewater` and the `--ab nowhitewater` arm.
- Tests: `tests/rendering/test_water_flow_gpu.cpp` (`[whitewater]`).

## Context

A river's foam comes from four places:
- the shoreline, where the water is thin;
- obstacles, with a lip on the upstream face and a widening wake behind;
- fast or accelerating water;
- the foot of a falls.

Film emits it from a whitewater simulation, on curvature, acceleration, vorticity and depth (Houdini). Games paint or
bake it into a foam mask from the river spline and a coarse 2D simulation around the rocks (Uncharted 4's rapids, UE's
river tools, Valve's painted flow maps).

The engine had the first: the shoreline band, read from the scene's depth, so any rock breaking the surface got a ring.
A ring alone reads as scum. It has no bake step and no simulation, and a sheet made by a tool knows nothing about the
rocks an art agent placed.

## Decision

- **Wakes are read from the scene's depth, up the current.**
  - Six probes over `wakeLength` metres step back along the local flow, alternating sides and spreading about 17
    degrees.
  - Each projects a surface point and reads the depth there. The water counts as blocked where a face stands within
    1.5 m in front of the point, or where the water is under 6 cm deep.
  - The nearest blocked probe sets the wake, fading with distance.
  - **A bank is not an obstacle.** It is blocked water too, but the current runs along it, not into it. So the wake's
    source, and the lip's, must have open water 0.9 m to either side across the flow. A bank has ground on one side,
    and without this test every bank of a bending channel trailed a wide white band.
  - Two probes 0.3 m and 0.7 m downstream make the lip. They count a face only within 0.45 m in front of the point.
  - The probes give out gradually over the outer 8% of the frame and toward their reach (2026-12-24). Cut off there, a
    rock at the bottom of the picture left two copies of its outline in foam up the current, each ending on a ruled line.
  - Off the frame, behind the camera, or a face more than 1.5 m in front (the foreground) counts as unknown, which is
    open water.
- **Froth comes from the lane's speed:** from 1.4 times the ordinary speed, or 1.2 m/s. So riffles, narrows, a falls'
  face and the churn ADR-3182 carries below it all froth.
- **No current, no whitewater.** The signal is gated by speed (0.04..0.35 m/s). A pond with a rock in it stays a pond.
- **The texture is a combed noise:** a short line integral up the flow, carried at the water's speed under bounded
  advection. Its coverage grows with the signal, so a strong wake is a tongue of foam and a weak one a few streaks.
  A ridged octave 2.7 times finer laces it, so a patch is a web of bubbles with dark holes in it. The first pass had
  one smooth octave, and its foam read as flat white cut-outs. Finer than a couple of pixels, each octave fades to
  its mean.
- **Packing.** The amount rides `emissive.w` and the wake length `params.w`. The record's pipeline variants strip
  different blocks, so a field appended to it would sit at a different offset in each; these two lanes are free in all
  of them. The code is in tagged blocks gated on the amount. At 0, a GPU test holds the surface byte-identical to the
  shader with the blocks removed.
- **Defaults and the lever.** The stream look sets `whitewater` 1 and `wakeLength` 2.5. `--ab nowhitewater` measures
  the cost; no tier turns it off.

## Consequences

- Rocks scattered in a stream get a lip and a trail with no authoring. The skill tells agents to put real rocks in the
  water.
- A rock wider than about 1.8 m across the flow fails its own side test and casts no wake. A post, a boulder or a
  pier does.
- It is screen-space. An obstacle off the frame upstream, or hidden behind something nearer, casts no wake, and the
  wake can pop in as an obstacle enters the frame's edge. The robust answer is a per-sheet foam mask baked against the
  scene's geometry when the water is made: a follow-up.
- **Cost.** Measured with `avgen --headless --live-frame --size 1920x1080 --ab nowhitewater --ab-blocks 8` on a copy of
  a Studio project's stream (4.6 m wide, scene reflections on, 640 triangles):

  | view | water in frame | GPU frame | whitewater |
  |---|---|---|---|
  | from downstream, looking up the stream | about a quarter | 20.98 ms | +0.28 ms (pairs +0.22 to +0.49; inside the 2% floor) |
  | low over the bank, along the stream | about half | 19.60 ms | +0.56 ms (pairs +0.41 to +0.61; a result) |

  That is about 1 ms at 1080p for a frame full of water: eight extra depth reads, two of them conditional, and a
  six-tap comb per pixel.
