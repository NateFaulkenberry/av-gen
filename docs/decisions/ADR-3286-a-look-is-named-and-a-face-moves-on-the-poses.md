# ADR-3286: A look is named, and a face moves on the poses' own seconds

Status: accepted

## Context

Poses gave the head three angles. Looking at somebody took trial and error, and was wrong as soon as either moved. A character with face shapes could not use
them in a performance.

## Decision

- A pose may say `look`: `ahead`, a place, or one of the cast or one of their hands. It holds until another pose says otherwise. The scripts work out neck and head from where both are, five
  times a second, inside what a neck does (50 degrees up and down, 75 to the side). `head` is added on top. A cast that looks at each other is performed twice, since the first time nobody knows where the others will be.
- A pose may say `face`: how much of each of the model's own shapes. A shape that is not named stays. The change ends on the pose's second. The weights are part of the take's one clip.
- `checkTake` measures both on the engine's clip: `gaze` when the face points more than 25 degrees off, `face` when a weight differs by more than 0.02 from
  what was asked, or the shape is not there.
- The names of the shapes are the model's. They are listed by `character.inspect`, and one it does not have is refused.

## Consequences

A look turns the head only. Eyes with their own bones do not turn, and a target behind the shoulder needs `hips_turn` or a step; the finding says so. A
character without shapes acts with its body, as before. No speech: lips on words are not part of this.

## Tests

`tests/unit/test_performance_check.cpp` (a head turned away, a face that does something else, a face lost on the way), `tests/unit/test_performance_format.cpp`,
`tests/integration/test_character_lane.cpp`.
