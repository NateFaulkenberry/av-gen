# ADR-3297: A filmed clip says so, and is cleaned as one

Status: accepted. Builds on ADR-3289.

## Context

`smooth`, `ground` and `clear` exist as clip options (ADR-3289). A filmed clip needs all of them, every time, and three things more: smoothing that does not take the edge off a
quick gesture, hands that are not bent back further than a wrist goes, and a way to repeat.

## Decision

These are options of a clip in `performance.build`, not a tool that writes a cleaned file: the raw motion stays, and every step can be changed in the next take.

- `"filmed": true` turns on `smooth` by part, `ground`, `wrists` 65 and `clear`. Each can be given apart and then wins.
- Its smoothing lets a part keep up to 2.2 times the frequency while that part moves fast. Shake is seen on a body that is nearly still.
- `"wrists": degrees` limits the bend between hand and forearm. The bend runs into the limit smoothly from 70 % of it on; the arm and the hand's turn about the forearm stay.
- `"loop": seconds` blends the end of the stretch into what the clip did just before the stretch, so place and pace both meet. It asks for that much clip before `from`.
- `"air": [[from, to, height]]` lifts the body off the ground and lets it fall. The reader sees the shape of a jump and leaves the feet on the floor: on a jump of a public-domain drill film
  its uncorrected answer raised them 2 cm.
- Feet that stand are held by the leg solver already, so there is no option for planting them.

## Consequences

The numbers come from the takes of one person and one reader. A clip that needs others gives its own.
