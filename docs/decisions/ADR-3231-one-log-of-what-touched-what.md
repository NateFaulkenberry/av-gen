# ADR-3231: One log of what touched what

Status: accepted

## Context

Plants, marks, sound and explanations all need to know what touched what. Four things in the engine already worked out
a contact of their own (foot IK, grass disturbance, body collision, staged beats), each for one reader and none that
could be asked about afterwards. Another reader would have meant another detector.

## Decision

- `src/contact/` holds one log and the detectors that write it. A detector names no reader, and a reader never calls a
  detector; a test reads the sources and fails on an include that breaks this.
- A record says who, with which part, what was touched and what it is made of, when it began and ended, where, how
  fast, how hard, how far apart the two were, and whether they touched, nearly touched, or tried to.
- The log is written only by a simulation step, by the same function for a played frame and a replayed one, and seek
  checkpoints carry it. The log at second t is a function of t. Records live in chunks that snapshots share.
- A footfall is read from the clip: when each foot comes down, and where, is found once for a clip, so noticing one
  costs a comparison of clip times and no pose. It is timed between frames, so 24 and 60 frames a second agree on when.
  What counts as still and low scales with the model, because models come in metres and in centimetres.
- A step that should have landed and did not is recorded too, as a near miss with its gap and its reason.
- What the recorder is set up with (who can touch, the plants, the solid ground, a craft's shape) is read from the scene
  as authored, never as the last frame shown left it, and a craft is measured in its own space. Whether somebody is
  there is asked at every step, from the scene and its timeline and not from the camera. A seek to 0 records nothing:
  no clip has been asked for yet, and the first frame records itself.
- Copies of one model share what is known of its clips.
- Recording is off until something reads contacts, and then a scene costs nothing for them.

## Consequences

- A crowd's people are not in the log. They are counted (ADR-3233).
- Feet are found by joint name. A skeleton whose feet are named otherwise has no footfalls, and an answer says so.
- During a cross-fade the footfalls are those of the clip being faded to.
