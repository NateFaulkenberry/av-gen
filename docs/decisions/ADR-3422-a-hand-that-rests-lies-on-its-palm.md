# ADR-3422: A hand that rests lies on its palm

- Status: Accepted
- Date: 2026-12-31
- Related: ADR-3282 (a performance is data), ADR-3287 (a hand on a thing), ADR-3387 (the body has a part in what a
  hand does)
- Code: `src/ai/character_motion/lying.py`, `acting.py`, `rig.py`, `src/ai/performance_check.cpp` (`measureRests`,
  `findRests`, `findEarlyHands`), `src/ai/character_lane.cpp` (`handsAtRest`, `notFlat`), `performance_format.cpp`
- Tests: `[adr3422]` in `tests/unit/test_performance_check.cpp`, `test_performance_format.cpp` and, with a real Blender,
  `tests/integration/test_character_lane.cpp`

## Context

A person looked at three performances and saw the same fault in each: hands in the lap held outwards, a hand on a table
standing on its thumb, and a hand that left the bench before the body had sat down. The measuring found nothing.

- A hand was set down by the lowest of its skin. On a hand whose thumb is modelled straight out of the palm that is the
  thumb, and the palm hung two to five centimetres in the air. On one whose fingers are curved at rest it is their tips.
- The words for a hand on a knee were made for a body that stands and bends over: fingers and elbow outward. A seated
  body got the same.
- Whether a hand holds the body as it sits was nowhere written and nowhere measured.

## Decision

- **A resting hand is laid down, not lowered.** While it lies, the thumb goes beside it, along the surface, and the
  fingers go straight, bent back a little at the knuckles where a thick heel would otherwise hold the palm in the air. The
  side it then lies on is found from its own skin (the flat side of its hull nearest to where the palm looks), and that
  side is laid on the surface under it, tilted or not. Fingers open just before it is there and close after it has left.
- **On a seated leg** the fingers go along the thigh and a little inward and the elbow hangs beside the body. How far the
  leg is seated is read from hips and foot, so a body that stands and leans on its knees keeps the old way. `along` says
  how far up the leg.
- **The measuring reads it off the skins of the clip**, whoever made it: the air under the palm, under the outer part of
  the fingers and under the thumb, the angle between palm and surface, and where the fingers point from the body and from
  the leg. `hand_rest` and `hand_out` are findings; every rest is listed in `handsAtRest`.
- **`hand_early`**: in a sit, a hand that is down at the seat and comes up before 0.3 s after the hips are down.
- **What is meant stays possible**: `"flat": false`, a `curl` over 0.45, a hand on the `hip`. None of them is a finding.
  A `palm` of its own for a hand on a leg is obeyed, and measured.
- It belongs to the second way of making a take (ADR-3387), which nobody had published with. Takes of the first way are
  built again as they were, to the last joint.

## Consequences

An agent hears of a hand on its thumb from the check and not from the person who watches the film. A take somebody
approved can now have findings it did not have; it stays as it is until somebody makes it anew.

A thing narrower than 12 cm both ways, thinner than 5 cm one way, or one that gives way is held: a hand on it is not laid flat and not measured. Where the thumb
lies under the hand in the model itself and has no bone, it cannot be moved, and the check says that the hand rests on it.
