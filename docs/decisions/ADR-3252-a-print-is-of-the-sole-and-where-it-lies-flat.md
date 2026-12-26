# ADR-3252: A print is of the sole, and where it lies flat

Status: accepted

## Context

A footprint (ADR-3246) was centred under the foot's joint, which is the ankle, was a fixed part of its owner's height long and
lay the way its owner faced. A sole reaches further forward than back from the ankle, so every print lay behind the foot that
left it: its middle by 15 % of a foot's length for one model and 43 % for another, and it was 20 % too short for the first and
half as long again as the foot for the second.

A contact also begins as a foot first touches. That may be with the heel alone, or while half of another clip is still in the
picture, when the clip that is coming has the foot somewhere it is not drawn.

## Decision

- **The sole is read from the model's own mesh**: the vertices the foot's joints move, posed by the clip at the moment the
  foot is flattest, seen from above, those in the lower half of its height. The smallest box round them is the print's length,
  width and heading. A round one, as a hoof, points as its owner does. Copies of a model share it.
- **A print is laid when all of the sole is down, where it is then.** The log keeps prints as a list of its own beside the
  contacts, so when a contact begins, and every answer to it, is as it was.
- **None is laid in a pose that is half another clip's.** The foot leaves one where it stands once that is over, if it is still
  flat, and none if it has lifted. A foot that has not moved since leaves no second.
- **One of a crowd leaves its print as it touches, at the place it is about to lie flat**, going on as it goes. In the first
  moments of a new clip it leaves none.
- **Every other answer to a step starts under the middle of the sole too**, as it touches: a glow, rings, dust. How far a foot is
  from the ground is still told from under its joint.
- A size given in a rule is still the print's length, and its width follows the sole.

## Consequences

- Without a mesh on the foot's joints a print is as before.
- A foot that slides in its clip, because the body goes faster or slower than the clip walks, slides out of its print.
- One of a crowd that spins on the spot takes its feet round with it, and its print does not follow.
