# ADR-3387: The body has a part in what a hand does

- Status: Accepted
- Date: 2026-12-29
- Related: ADR-3282 (a performance is data), ADR-3283 (the character lane), ADR-3286 (what is measured), ADR-3287
  (a hand on a thing)
- Code: `src/ai/character_motion/takepart.py`, `rig.py` (`_over`, `_ride`, `_led`), `acting.py`,
  `src/ai/performance_check.cpp` (`findStillBody`), `src/ai/character_lane.cpp` (`wayOf`, `stillOnPurpose`)
- Tests: `[adr3387]` in `tests/unit/test_performance_check.cpp`, `test_performance_format.cpp`,
  `test_character_lane.cpp` and, with a real Blender, `tests/integration/test_character_lane.cpp`

## Context

A person looked at a figure that sits with a hand on the bench and then puts the hand in its lap, and called the arm
mechanical. The arm was sound: no snap, no wrong bend, nothing for the measuring to find. The pose moved the hand, and
nothing else in the body moved at all. The cure was written by hand into that one performance. Whoever writes the next
one would make the same dead arm, and be told nothing.

Two faults of the tool came to light on the way. A hand that passes from one thing to another between close poses
darted: each move took the speed at the key they share from the other's old way, and the two added up. And a hand laid
on a thigh was left in the air when the tool lifted that leg for a step, since the foot is lifted after the hands are
placed.

## Decision

- **The check points it out.** A hand that goes a real way while head, chest and hips stand still is a note, not a
  finding: a robot may be meant.
- **The body joins in by itself.** For a pose that moves a hand, the tool adds what a body does with it: the weight
  goes off the hand before it lets go, the shoulder and elbow lead, chest and head go a little toward the place, the arm
  that stays gives a little, the fingers close last and the chest settles. How much grows with how far the hand goes and
  with what it bore. A short way gets next to nothing.
- **What the pose says wins, to the letter.** A pose that names any of `hips`, `hips_turn`, `spine` or `weight` gets
  nothing added to the trunk; `head` or `look`, nothing to the head; `shoulders` and `curl` likewise. That holds also
  when the value named hardly changes: guessing which numbers were meant would make a performance hard to foresee.
- **`body`**, 0 to 1, in a pose or in `style`: how much of it. 0 is stillness that is meant, and silences the note.
- **The two faults are mended**: where the neighbouring move is made anew too, the speed at a key comes from the keys;
  and a hand on a leg goes along when that leg is lifted.
- **A take keeps the way it was made.** Its record says `"way": 2`; one that says nothing is of the first way. A
  performance whose published take is of the first way is built again that way, and the answer says so
  (`madeAsBefore`). Published means somebody looked and agreed. Another name, or a `body` in the performance, takes the
  new way.

## Consequences

Published takes built again come out the same to the last joint. New performances look less like machines without
anybody asking for it, and move by a few centimetres where the hands alone were written.

A hand that hangs from the shoulder or the chest goes along when the chest leans, so its place in the scene shifts by
some centimetres; one on a thing or on `root` does not. A body that sits close to a wall may lean into it: the measuring
says so (`through`), and the pose can then speak for the trunk.

A performance that repeats the same `spine` and `head` in every pose gets no help. The note still tells its writer.
