# ADR-3263: A hand that changes what it lies on goes one way

Date: 2026-12-29. Goes on from ADR-3291 (an arm goes from pose to pose the way an arm goes).

## What was wrong

A seated character took a hand from the bench to its knee, and it looked like a machine. The hand slid level forward for 0.3 s, almost stopped at a
corner, and came back and up: 50 cm for two places 30 cm apart. Hand, elbow and wrist started in one picture and stopped in one, and the shoulder
stood still.

A hand's key has a place and what it goes with: the ground, the chest, a thigh. From key to key the rig eases both at once, the place in the resting
body's own space. The thigh of a body that sits is turned by 90 degrees from there, so the two together make a hook.

## What is done

In `rig.py`, for a move between two keys whose hand goes with different things:

- The hand goes from the first, wherever that has got to, to the second, wherever that is, in one bow up and away from the body. It is slow off,
  soonest fast and softly down. A key it goes through without a stop keeps its speed.
- The elbow is ahead of the hand, and the wrist behind it: the hand hangs back a little, more the faster it goes. The shoulder comes up by up to
  3.5 % of the arm's length and is on its way first.
- How much of this is used depends on how much of a hook the old way was: none up to 1.2 times as long as the new one, all from 1.4 times.
  A way that was good stays as it is.

The bench to the knee is now 32 cm, at most 0.9 m/s (it was 1.1), and over the last five pictures it goes 0.40, 0.27, 0.16, 0.07 and 0.02 m/s.

Nine other takes that pick up, set down, carry while walking, hand over, drop, throw, toss, catch and push a plant were built again: no wrist, elbow
or head in them moved by 2 mm.

## Known

- A finished take keeps its movement until it is built again.
- A tremble laid over such a move is not in the hand while it goes from one to the other.
