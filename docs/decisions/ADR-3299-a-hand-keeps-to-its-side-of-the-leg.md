# ADR-3299: A hand keeps to its side of the leg, and rests where the person's rested

Status: accepted. Builds on ADR-3289 and ADR-3297.

## Context

A filmed arm put on another body keeps its angles. On a character with thicker thighs a hand that hung beside the person's leg hung behind its own, or between the two, for up to three seconds. `inside` did
not see it: a hand is thinner than the depth that counts as a fault, and behind a leg is not inside it. It also missed thighs altogether on skeletons whose thigh skin hangs on twist bones, because it
only knew the skin of the joints with a part to play.

Hands the person had on their hips lay across the front of the pelvis on a character with long fingers. The wrist was where the person's was; the fingers were twice as long.

## Decision

- `performance.check` has a finding `behind`: over 35 % of a hand's skin is behind its own thigh, as the knee sees behind, and not outside the leg, for 0.25 s or longer. A back pocket is above it and an arm that swings past is
  quicker.
- Skin on a bone with no part counts as that of the nearest joint above it that has one, for `inside` and `behind`.
- `clear`, in a clip that says `filmed`, brings such a hand beside the leg, by the same search that takes a hand out of the body.
- `on: hip` measures the hand. If its fingers would reach past the front of the body, they point down the outside of the leg, and the palm lies a little higher. A shorter hand lies as before.
- A resting hand is not guessed from the film. The agent, who knows what the person described, puts the hand `on` the part; the skill says so.

## Consequences

Takes checked before can have new findings, `behind` and `inside`, the next time they are checked. A hand that is meant to be there is accepted by name when the take is published. A hand that hangs behind the leg but outside it is not a finding, since an arm that swings
is there too; from the other side of the body its fingers can still show. That is for the eye, and is mended with a posed hand.
