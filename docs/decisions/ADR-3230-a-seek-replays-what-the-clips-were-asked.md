# ADR-3230: A seek replays what the clips were asked

Status: accepted

## Context

A seek replays the bodies from a checkpoint (ADR-700), and bodies after a seek equalled bodies after a play to the last
bit. Their poses did not. A clip player remembers when each clip was asked for and how its rate has followed the body
since; the replay moved the bodies and asked for nothing, so the landing frame asked for a clip that started there and
then. A scrub, and a render that starts part-way, drew every walker somewhere else in its stride: joints up to 2.1 m
from the full render's on Glowmere Valley 2 and 3. Nothing failed, because every parity test compared bodies.

Contacts are read off poses, so contact events would have differed between a play, a scrub and a range render.

## Decision

- Every replayed step asks what a frame asks, in the same order: the bodies' clips, the sequence's clip cues, the
  players. `EntityWorld::publishLocomotion` and `applyRootMotion` are one function each for a play and a replay.
- Posing is done on a replayed step only where a pose is itself history: the last steps before the landing for a rig
  whose feet read the ground under their last pose (32 steps; 8 left micrometres, 16 none) or that is posed at a rate;
  the step a stance begins, and the landing step, for feet held through a stance (ADR-987).
- Checkpoints carry the players' clocks, the clip requests and the stances. Their key covers the nodes, the rigs, the
  cues and what each motion chain is made of.
- Motion chains are prepared before a seek, as before a played frame. A fresh process replayed without them.
- The frame a seek lands on shows the replay's last step and does not step the bodies again.
- Over a frame of no time (a pause) a body keeps its speed and turn rate.
- A seek to zero replays no poses, so a render from zero is what it was.

## Consequences

Scrubs and range renders change, to match the full render. A seek that replays from zero costs what it did (60 s of
Glowmere Valley 2: 2.1 s of processor time before and after). A scrub onto existing checkpoints in a scene with feet on
the ground replays up to 32 more steps, about 18 ms there. Not covered:

- A live view that poses distant rigs at a lower rate holds some of them on a different grid instant after a scrub:
  under a millimetre where measured. Renders do not use that rate.
- A seek over its work budget still falls back to the window (ADR-700), which is not exact, and says so.
- Live reactions that have no replayed signal are not rebuilt.

## Tests

`tests/unit/test_rig_seek_pose.cpp`: exact palettes for play against seek (forward, backward, two frame rates), a render
from part-way against the full one, scripted clips through the engine, and a pause in a walk.
