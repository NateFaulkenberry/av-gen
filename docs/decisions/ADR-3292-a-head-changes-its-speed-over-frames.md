# ADR-3292: A head changes its speed over frames, not in one

Status: accepted

## Context

A viewer saw jitter in the head of a dancing character. No check had found it.

Measured per frame, the head turned up to 35 degrees in one frame and back over the next ones, thirteen times in 2.6 s, while the chest never turned more than 5 degrees in a frame. The spikes came from
the keys: a pose that said where to look, followed 0.22 s later by a pose that did not. The gaze was let go after a stretch too short to hold it, so the head fell towards the bare pose and was fetched
back by the next one. A gaze has since been kept through short poses, and that took the spikes out.

Two things were left. Keys a tenth of a second apart still met at corners, 6 degrees a frame from one frame to the next. And the check for a joint that jumps in one frame excuses what lies within 0.2 s of a
strike. In a dance with a strike every 0.22 s that is every frame.

## Decision

- The neck's and the head's turns, as the poses and the gaze write them, are eased over five frames before the layers go on top. A laugh or a tremble keeps its beats.
- `performance.check` measures how the head turns on the chest, and how much that turning changes from one frame to the next, `headStepDegrees`. Over 12 degrees is a `head_step`. Strikes do not excuse it. The jittering
  dance measured 39. Performances that looked sound measured 9 or less, a roar with a tremble among them.

## Consequences

A performance built again has a head 5 to 15 % slower at the top of its fastest turns. A head that is meant to snap, a robot's, has to be accepted by name.
