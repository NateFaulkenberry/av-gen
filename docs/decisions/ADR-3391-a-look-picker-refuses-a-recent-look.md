# ADR-3391: A look picker refuses a recent look

Status: superseded by ADR-3421

## Context

A long set needs variety nobody has the hands to give. A shuffled playlist repeats: by chance soon, and an artist notices the second time. "Unlikely to repeat" is not a promise that can be tested.

## Decision

A project may hold `lookPickers`. A picker has slots, and a look is one choice for each:

- `layers`: one of several shader layers (or none), shown by their opacity (ADR-3390);
- `values`: one of a list of values for a parameter, cut at the start of the change, or blended when asked;
- `range`: a number, whose range is cut into steps: two numbers in one step are the same number to the memory.

At a trigger it draws `candidates` looks from a generator that is a function of the seed and the count of looks picked so far. **A candidate that equals one of the last `noRepeat` looks is thrown away, whatever
its score.** If every candidate was, the combinations are gone through from a drawn place until some that are not barred are found; as fewer are barred than exist, they are. So the guarantee holds for the
smallest spaces too, and does not depend on luck. When every combination is among the last N, the more recent half stays barred: nothing shows twice running and the order is not a loop.

Among those left, the best is the one least like the remembered looks, the latest counting most. The distance is measured slot by slot with the slot's weight: another option is 1, another of the same
family 0.5, a number its distance over the range. Showing the option that shows now, or its family, costs more; so does an option used often, and one tagged with an energy far from the music's.

A locked slot is left out of all of it: the combinations are those of the slots that can move.

**A crossfade is computed as shares**, not opacities. A look half way in has 0.5 of A and 0.5 of B; a third asked for then takes from both. The opacities are worked out from the shares and the drawing
order: the lowest layer that shows is whole, and each above it covers its share of what is there. So the light never dips, whichever is on top and however many are part way.

A layer or a parameter may be in one slot only, of one picker.

## Consequences

- `LookSequence::refused` counts the looks thrown away, and the tests check that it is not 0: a test that only saw no repeat would pass on a check that never matched.
- The generator is ours (splitmix64), not the library's, so the same seed gives the same evening on every machine.
- Changing the options or their weights changes what a seed gives. The memory is kept by names and survives it.
