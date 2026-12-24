# ADR-3233: Questions about contacts are answered by a scan

Status: accepted

## Context

An agent asks about a shot, not about the frame on screen: what did this character touch, was that foot on the ground,
why was the lantern not reached. The answer must not depend on what has been played, and "no" needs a reason.

## Decision

- A scan opens a copy of the project on an offline engine of its own and seeks through it once, on a worker thread and
  without a graphics device. The log that leaves is the log a render writes.
- The latest scan is kept with the project's revision. While it is current, `contact.query`, `contact.explain`,
  `contact.responses` and `contact.summary` answer at once; otherwise the first question starts the scan and says which
  job to wait for. Two questions never start two.
- For feet that the pose puts on the ground after the clip, a scan also measures how far each was drawn from it, by
  posing those characters at every step. The measurement sits beside the log, not in it.
- A crowd's contacts are totals for each second, from a run of a copy of the crowd: footfalls, plants, ground covered.
- Nothing needs to be set up in the scene.

## Consequences

- Any authored edit makes a scan old, even one that could not have moved anything.
- A live show is close to the scan and not equal to it: its frames are not the scan's grid.
