# ADR-3297: A filmed clip says so, and is cleaned as one

Status: accepted. Builds on ADR-3289.

## Context

`smooth`, `ground` and `clear` exist as clip options (ADR-3289). A filmed clip needs all of them, every time, and three things more: smoothing that does not take the edge off a
quick gesture, hands that are not bent back further than a wrist goes, and a way to repeat.

## Decision

These are options of a clip in `performance.build`, not a tool that writes a cleaned file: the raw motion stays, and every step can be changed in the next take.

- `"filmed": true` turns on `smooth` by part, `ground`, `wrists` 65 and `clear`. Each can be given apart and then wins.
- Its smoothing lets a part keep up to 2.2 times the frequency while that part moves fast. Shake is seen on a body that is nearly still.
- A reader can put a limb somewhere else from one picture to the next, with calm on both sides. In a filmed clip the two sides are led to each other over 0.2 s.
- `"wrists": degrees` limits the bend between hand and forearm. The bend runs into the limit smoothly from 70 % of it on; the arm and the hand's turn about the forearm stay.
- `"loop": seconds` blends the end of the stretch into what the clip did just before the stretch, so place and pace both meet. It asks for that much clip before `from`.
- `"air": [[from, to, height]]` lifts the body off the ground and lets it fall. The reader sees the shape of a jump and leaves the feet on the floor: on a jump of a public-domain drill film
  its uncorrected answer raised them 2 cm.
- Feet that stand are held by the leg solver already, so there is no option for planting them. In a filmed clip it also lays down a foot that stands on its heel with the ball less than about
  3 cm off the floor (a camera reads that tilt badly, and the foot then turns about its heel), lifts the shortest steps 3 cm, and keeps a foot where it stood when the clip is cut less than
  0.4 s after it begins to slide off. A small tap of the foot is lost with it.
- `clear` weighs a hand in the head three times as much as it does for other clips. Weighed so everywhere, it put a hand that hung at a thigh through between the legs.
- All of this is only for clips that say `filmed`: a performance made before builds exactly as it did.

## Consequences

The numbers come from the takes of one person and one reader. Tried on an exercise drill by somebody else, which they were not chosen on, on two characters: shake, hover and leaps go nearly everywhere. What stays:
a foot that slides a few centimetres where a fast step lands on a character with much shorter legs than the person, a foot that hovers one to three centimetres after such a step, a hand that goes into the head or the legs of another build, a deep squat that goes a few
centimetres into the floor, and quick lunges that lose some reach. The check finds all but the last. A clip that needs other numbers gives its own.
