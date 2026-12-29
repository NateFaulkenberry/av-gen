# ADR-3261: A hand bends the plant it pushes

Date: 2026-12-29. Goes on from ADR-3235 (plants bend aside) and ADR-3250 (a hand on a thing).

## What was missing

A clip can have a character push a branch or a tall leaf out of the way, and the contact was noted. The plant stood still: only bodies
that pass press plants, and a hand is no body.

## What is done

- While a planned contact of a hand with a plant is open, each step writes one `Push`: the plant leans as far as the hand has gone since
  it met it, at the hand's height, whatever the plant's height and `givesWay` (`contact::pushFor` turns `leanOf` round).
- It is in the contact log. So a play, a jump and a render from part-way agree, and an edit forgets it with its contact.
- It comes on top of what bodies do there. Whoever pushes a plant stands beside it, and it leans away from them already; the most of each
  side alone, as between bodies, would take that off the hand's push, and the plant would stay behind the hand.
- It goes one way all about the root. Outwards from the root, as from a body, would turn it round between two samples of the map, which
  are 16 cm apart, and take half of it away.
- When the hand lets go, or the cue ends, the plant swings through upright and comes to rest within four seconds. What was trodden on gets
  up more slowly.
- A hand going away from the plant does not pull it. A hand that carries the thing moves it already and does not push it.
- `contact.responses` counts it in how far a plant leant.
- A narrow plant leans as one, a wide one parts by the hand (ADR-3259).

## Known

- What else grows within half a metre of the plant's root leans with it.
- It stops at what the plant gives: a hand that pushes a trunk goes into it. The clip has to be made for the plant, as for a wall.
- Only planned contacts. A hand that happens to go through a plant does nothing.
- Leaves of one model lean as one plant unless the model gives them names of their own (ADR-3235).
