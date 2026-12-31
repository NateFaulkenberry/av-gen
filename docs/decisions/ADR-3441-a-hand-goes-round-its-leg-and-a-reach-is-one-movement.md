# ADR-3441: A hand goes round its own leg, and a reach is one movement

- Status: Accepted
- Date: 2026-12-31
- Related: ADR-3287 (a hand on a thing), ADR-3289 (an arm in the body), ADR-3387 (the body has a part in what a hand
  does), ADR-3422 (a hand that rests lies on its palm)
- Code: `src/ai/character_motion/ways.py`, `rig.py` (`sample`, `_arm`), `takepart.py`, `src/ai/performance_check.cpp`
  (`measureInside`, `findInside`), `src/ai/character_lane.cpp` (`bodyOf`)
- Tests: `[adr3441]` in `tests/unit/test_performance_check.cpp` and, with a real Blender,
  `tests/integration/test_character_lane.cpp`

## Context

The owner watched two finished clips. In one a hand went from the bench to the leg straight through the thigh: 62 mm deep
for a third of a second. The check had passed it, because an arm in the body was a fault from 60 mm on, looked for on
every third frame, and a hand is thinner than that. In the other a hand reached onto a shelf "like a machine": poses put
it before the shelf, over it and on it, and each was a move of its own that ended in a stop. The body's part was worked
out for each of those moves too, so a long reach moved the body as little as three short ones.

## Decision

- **`clear_legs`.** After an arm is solved, the skin of the hand is tried against both legs on every frame it is on its
  way. Where it is in one by more than 12 mm, the wrist is moved off the front of the leg and to the outside: the
  cheapest way through a grid of offsets, where being in the leg, going far and changing fast all cost. It is nothing
  where the hand is held or lies, so places and seconds stay as posed.
- **`flow`.** Moves that follow each other without a pause, one of which only passes over a thing (`back`), are one
  reach. The wrist's way is the sum of their strokes, each with a soft start and end and begun before the one before
  has ended. How far they overlap is found for each place on the way: as far as the hand stays out of the thing (3 mm). Where
  they would overlap by less than half, the reach goes from key to key as before: such strokes stop harder. A place
  where the hand turns back, as in a wave, is not passed over.
- **The body has its part in a reach once**, by its whole length.
- **The check:** a hand is in a leg from 25 mm on and a forearm, which has a sleeve, from 40, looked at on every frame
  near it, and then only with a fifth of it in there: a thumb that brushes the leg a hand hangs beside is as deep as a
  hand that goes through. From 60 mm on it is a fault with any part. The finding says from when to when. The trunk and the head keep 60 mm: fur and sleeves lie there.
- **No check for a mechanical move.** A stop on the way is right in a wave, an offer or a fright, and nothing in the
  numbers tells those from a bad reach. The skill says what to look for instead.
- Both are for performances made the new way only. One that was published before is built again as it was.

## Consequences

- A reach arrives a few frames before its second and rests there: it slows down for longer.
- The clearing goes by the resting skin of each leg, moved with its bone. At a much bent hip the drawn skin differs a
  little; the check reads the drawn one.
- A thick hand that comes to a thing close to its edge can still slow down much over it: there is no room for the bow.
  A place further in, or one higher over it, gives room.
- Takes published before are not touched, but many would be told of a hand in a leg if they were checked again: about
  half of 88 looked at. Those measured a second way do have the hand in there, mostly for a few frames or by 30 to 50 mm.
