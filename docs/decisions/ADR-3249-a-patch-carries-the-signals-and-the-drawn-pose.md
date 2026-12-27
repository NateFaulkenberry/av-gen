# ADR-3249: A patch carries the signals and the drawn pose

Status: accepted. Extends ADR-3242 and ADR-3248.

## Context

`document.patch` reads the whole scene again and replays the characters to the playhead (ADR-3242). Three things did not come
through it. A route's smoothing and envelope started from empty, so everything a sound drives jumped: 514 items one frame later in
Glowmere Valley 3, plant glow for the most part. The frame after it had no motion blur, since no character knew where it had been.
And a rotation the project had set as 180, 71, 180 came back as 0, 109, 0: the same turn, but the project's own value was dropped as
if the patch had written over it, and a route on one of its angles would then have turned it the other way.

## Decision

- **A route that is the same goes on**: same source, target, component and chain. It keeps its smoothing, its envelope and its level.
  A new or changed one starts empty.
- **Every character goes on from the pose it was drawn in**, and from the second it was drawn for. One that is posed at a rate, for
  being far off, holds that pose until its next beat while the piece plays, as it would have. A standing piece poses it at once, since the
  edit may be of its pose.
- **The replay goes to the last frame's second**, not the coming one's, which a live transport has already moved to.
- **An override that turns the same way as the rebuilt rotation is not a conflict.** The session's angles stay.

## Consequences

- After a patch the piece is what a scrub to the same second gives, and what sound drives does not jump at all.
- Undo and rollback that read the scene again have the pose and the second too. A rollback loads its routes afresh first, so
  their smoothing still starts again there.

## Limits

- **A scrub is not quite a play** for animals and wanderers that steer round each other: in Glowmere Valley 3, 92 items differ
  one frame after a scrub at 2.5 seconds, by a few centimetres up to about 15. A patch moves the same ones, by about as much. That is older than this.
- The live transport is tested on a fixed step, not on the window's own clock. Its seconds are sums of steps, so contacts made after
  a patch differ from an untouched play's in the fifteenth decimal; no pose and no place does.
