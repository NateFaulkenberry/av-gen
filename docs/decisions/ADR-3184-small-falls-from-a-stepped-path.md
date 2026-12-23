# ADR-3184: Small falls from a stepped path

- Status: Accepted (2026-12-22), eng/water-step2. Builds on ADR-3182 (the channel strip), ADR-3183 (whitewater),
  ADR-985 (cascade shading).
- Code: the height and plan-view interpolation of `scene::buildWaterChannel` (`src/scene/water_sheet.cpp`), the
  stream look's `cascade` (`src/api/water_tools.cpp`).
- Tests: "a step down stays a step, pours steeply, and churns below" (`tests/unit/test_water_flow.cpp`); "a stepped
  stream pours white down its face..." (`tests/rendering/test_water_flow_gpu.cpp`, `[cascade]`).

## Context

A stream with a ledge in its bed should pour over it. The engine already shades a steep water face about its own
plane and lays whitewater streaks on it (ADR-985, `cascade`). That needs a face steeper than 20 degrees down the flow,
and a tool-made sheet never had one, for three reasons:
- the step-1 channel interpolated heights by the Catmull-Rom it uses for the plan view, which overshoots at a step
  (the water rose before it dropped);
- the uniform Catmull-Rom looped wherever neighbouring points were unevenly spaced (two points half a metre apart
  between two points ten metres apart is exactly a falls), and the ring check then refused the channel;
- nothing made the water at a falls' foot look agitated.

## Decision

- **A falls is two path points close together**, the second lower by the drop. No new argument and no new mesh kind.
- **Monotone heights.** Heights between points follow a Fritsch-Carlson monotone Hermite curve, by the share of the
  segment's length covered. A step has zero slope at both its points and is steepest in between: 1 m over 0.8 m of
  run is a face of about 60 degrees, with no lip above it and no dip below.
- **A centripetal Catmull-Rom plan view**, which neither loops nor overshoots with uneven spacing.
- **The face** runs at up to four times the stream's speed (ADR-3182's headroom), and the stream look's `cascade` 1.2
  whitens it.
- **The pool below** carries the falls' speed on for about three channel widths (ADR-3182), so ADR-3183's froth
  churns there and then calms.
- **The ground must step too.** The water is a sheet; ground that does not step leaves the lower reach floating or the
  upper one buried. The skills tell the art agent to model the ledge and report its position and drop, and the engine
  agent to place the two points over it.

## Not done

- **Spray and mist** at the foot, which would be particles.
- **Water that overhangs** a ledge, which needs a sheet that leaves the bed, not a strip that follows it.
- **A ground-height read** so the tool can check a step against the ground. The level is still set by eye.
