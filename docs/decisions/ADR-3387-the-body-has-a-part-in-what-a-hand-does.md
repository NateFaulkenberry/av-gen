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
- **The body joins in by itself.** For a pose that moves a hand, the tool adds what a body does with it, and how much
  is a matter of the move, not one amount. A hand that bore weight has the weight taken off it first: over to the other
  side, as in the take a person approved. A long reach turns the chest and the shoulders after it and shifts the hips;
  one above the shoulder raises that shoulder, drops the other and has the ribs give way to the far side. What belongs
  to a hand that is out there lasts as long as it is; the rest swells and is gone. A short way gets next to nothing.
- **Nothing starts or stops together.** Eyes, then weight, chest and shoulder, then elbow and hand; the chest comes to
  rest after the hand. Moves that carry one way on (up in front of a shelf, over it, down on it) are one reach: the
  weight shifts once, not at every place on the way.
- **The head turns to a thing the hand goes to**, before the hand leaves, and comes back when the hand is there. In
  the air, or on the own body, it only glances.
- **What the pose says wins, part by part.** Other numbers for `hips`, `hips_turn`, `spine` or `weight` leave the trunk
  to the pose; for `head`, or any `look`, the head; `shoulders` and `curl` likewise. The same numbers as in the pose
  before say nothing: whoever writes poses often copies them, and a copy asks for no stillness.
- **`body`**, 0 to 1, in a pose or in `style`: how much of it. 0 is stillness that is meant, and silences the note.
- **The two faults are mended**: where the neighbouring move is made anew too, the speed at a key comes from the keys;
  and a hand on a leg goes along when that leg is lifted.
- **A take keeps the way it was made.** Its record says `"way": 2`; one that says nothing is of the first way. A
  performance whose published take is of the first way is built again that way, and the answer says so
  (`madeAsBefore`). Published means somebody looked and agreed. Another name, or a `body` in the performance, takes the
  new way.

## Consequences

Published takes built again come out the same to the last joint. New performances look less like machines without
anybody asking for it. The first amounts, a few centimetres at the head, could not be told from the old take by eye;
these are of the size a person approved.

A hand that hangs from the shoulder or the chest goes along when the chest leans, so its place in the scene shifts by
some centimetres; one on a thing or on `root` does not. A body that sits close to a wall may lean into it: the measuring
says so (`through`), and the pose can then speak for the trunk.

A pose that changes the spine by a single degree has spoken for the trunk and gets no help with it. The note tells its
writer. Who wants the body dead says `"body": 0`.
