# ADR-3210: A particle system's direction can be driven

Status: accepted, 2026-12-25 (the owner saw the before and after of Event Horizon's look)

## Context

Event Horizon animates the direction of three particle systems and drives a fragment's slowest and fastest launch
speed. None of those five targets existed: a particle system had `speed`, which scales both speeds, and no `direction`.
So the gas the star loses went straight up instead of along its orbit.

## Decision

- **`particles/<name>/direction`** is a parameter, seeded from the scene. Undriven, it is the scene's own value, whatever
  its length, so every other scene draws what it drew. The slider stops at 1; the value does not.
- **Event Horizon's two speed responses become one** on `particles/fragments/speed`, at -0.63: the same 3.4 off the
  middle of 5.0 to 5.8.
- **Its gas is pushed sideways far less** (`orbit` -0.3 instead of -4.2). That push adds speed all the way round. With the
  direction working it flung the stream about 41 m out, past the camera at 34 m, and the stream filled the frame.

## Consequences

- The stream now leaves along the star's orbit and falls inwards, so the scene looks different from before. Over one lap of 42 s
  the light steps are the same (p99 4.75 and 4.74), and the stream never crosses the black disk in the frames looked at.
- While the star is behind the hole the stream is hidden, where today it stands in an arc above it. About a tenth less
  of the picture moves over the lap (24.6% against 26.8%), and its lensed image under the hole has hard ends.
