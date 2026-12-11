# ADR-2500: the viewport's detail limits keep the live ladder's draw-distance lever

- Status: Accepted (2026-12-11)
- Builds on ADR-1094 (the draw-distance lever's CPU half rides on the engine's detail limits), ADR-186 (viewport limits set every frame).
- Code: `src/app/interactive_resolution.cpp` (`viewportDetailLimits`), `src/app/application.cpp`
- Tests: `tests/unit/test_interactive_resolution.cpp`

## Context

The application sets the engine's detail limits every frame from a default-constructed `DetailLimits` (distanceScale 1).
`serviceLiveQuality` writes the ladder's `distanceScale` into the limits only on the frame a rung changes. So the CPU
half of the lever (entity bands, rig rates) held the ladder's value for the transition frame and was reset to 1 for every
frame after, while the GPU half (renderer quality settings) persisted. A ladder that drops draw distance therefore saved
only its GPU cost.

## Decision

The per-frame limits are built by `viewportDetailLimits(lift, drawDistanceScale)` with the scale taken from the renderer's
current quality settings, the value the ladder last applied. Offline renders are untouched (their limits leave it at 1).

## Consequences

- A live rung's draw distance now holds on the CPU for as long as the rung does. Live entity updates at a lowered rung are
  cheaper and distant entities freeze at their authored bands scaled by the lever, as ADR-1094 intended.
