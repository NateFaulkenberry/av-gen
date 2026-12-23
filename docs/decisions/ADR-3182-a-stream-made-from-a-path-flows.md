# ADR-3182: A stream made from a path flows: flow lanes on the channel sheet, and a per-surface speed

- Status: Accepted (2026-12-22), eng/water-step2. Builds on ADR-3171 (agents place the engine's water), ADR-099 (the
  lane encoding), ADR-914 (bounded advection), ADR-2020 (glTF water materials).
- Code: `scene::buildWaterChannel` and `buildWaterMeshGlb` (`src/scene/water_sheet.{hpp,cpp}`), `WaterSettings::flow`
  (`src/scene/water_surface.hpp`), the glTF surface's `fastestFlow` (`src/scene/composition.cpp`), the lane clamp in
  `shaders/water.wgsl`, `flow` and per-point widths on `scene.create_water` / `scene.set_water` (`src/api/water_tools.cpp`).
- Tests: `tests/unit/test_water_flow.cpp` (`[water-flow]`), the `[water-flow]` cases of `tests/unit/test_water_tools.cpp`,
  `tests/rendering/test_water_flow_gpu.cpp` (`[gpu][water-flow]`).

## Context

ADR-3171 let an agent lay a stream down a centreline, but the water was still. The sheet's vertex normals were +Y,
and the shader reads the normal as the flow lane: xz is the direction, y is the speed as a fraction of the surface's
`fastestFlow`. So the sheet read as "no direction, fraction 1". The surface's `fastestFlow` was fixed at the
still-water floor of 0.05 m/s, and the ripples drifted along +X whichever way the stream ran. The terrain's river has
had real lanes since ADR-099, baked from a `WaterBody`. A tool-made stream had no such thing.

How production does it (research in the review folder's `01-plan.md`): a flow map advects the surface's normal
layers. Two phases half a period apart, re-seeded each cycle, blended so contrast is preserved, hide the reset; the
engine already has all of that (ADR-914). The flow field comes from the course itself. The speed rises with the root
of the slope (Manning) and with the inverse of the width (continuity). Across the channel it is parabolic, slowest at
the banks.

## Decision

- **The channel is a strip, not an ear-clipped outline.**
  - `buildWaterChannel` samples the centreline (up to 8 samples a segment) and lays five lanes across each sample:
    bank, mid, centre, mid, bank.
  - Each vertex carries the river's encoding:
    - normal xz: the downstream direction, unit;
    - normal y: the speed as a multiple of the sheet's ordinary speed;
    - uv: a bed-depth guess for a frame with no depth, and 1 at the centreline down to 0 at the bank (what the
      glow and the flow streaks read).
  - The outline ring is still produced and checked as before (a fold is refused).
- **The plan view** is a centripetal Catmull-Rom. The uniform curve loops wherever neighbouring points are unevenly
  spaced, which every falls is.
- **Heights and widths** are interpolated by the share of a segment's length a sample has covered. Heights use a
  monotone Fritsch-Carlson curve, so a step never rises before it drops. Widths can differ per point: a path point
  may be `[x, y, z, width]`.
- **The speed multiple:**
  - `sqrt((S + 0.003) / (S_typ + 0.003)) * (W_typ / W)`, each against the channel's own median slope and width, so
    an even stream runs at 1 along its whole length;
  - clamped to 0.3..4 (`kWaterLaneHeadroom`);
  - carried on below a fast reach (at most 2.5, decaying over three widths);
  - smoothed once along the run;
  - times `1 - 0.7 r²` across.
- **A lane above 1 is new.** The shader clamps the lane to 0..4 and keeps a 0..1 fraction for the foam and the
  streaks. A terrain's lanes never exceed 1, so they draw the bytes they did; a GPU test holds that against the old
  clamp.
- **`flow` is a water key:** metres per second of the ordinary midstream current; 0, the default, means still.
  - A glTF surface's `fastestFlow` is `flow` when it is above 0, and the old 0.05 floor otherwise.
  - A plain imported sheet (no lanes) drifts along +X at `flow`.
  - A terrain ignores it.
- **The tools:**
  - `scene.create_water` takes `flow` for a path (default 0.5 m/s; refused for an outline or ellipse, which have no
    downstream) and per-point widths.
  - It reports `speeds` {ordinary, fastest, slowest} and warns when the path's last point is higher than its first
    (water runs from the first point to the last).
  - `scene.set_water {flow}` rescales the whole stream; a new `look` keeps the current's speed.
- **Seek = play.** Everything stays a pure function of the timeline second. A GPU test holds a played frame
  byte-identical to the same second reached by a seek.

## Consequences

- Agents get running water with one argument. The skills tell them to give the points upstream first, a height per
  point following the bed, and widths where the channel changes.
- No renderer pass, no new vertex attribute, no GPU cost: the shader advected along lanes already.
- Sheets made before this are still and stay still. To make one flow, re-create it from its path.
