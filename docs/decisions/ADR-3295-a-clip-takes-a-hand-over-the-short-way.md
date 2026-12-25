# ADR-3295: A clip takes a hand over the short way

Status: accepted

## Context

One turn can be written as a quaternion in two ways, q and -q. Blender mixes a fading layer with what lies under it number by number. If the two are written in different ways the mix goes the long way
round, although the two poses are nearly alike. Poses write each turn the way of the one before it, so after a palm that turned up and down again a hand at the side may be written the other way than the
same hand in a clip. In one performance a hand went from the side to a clip's hand, 30 degrees away, by way of a forearm turned 168 degrees, in 0.4 s.

## Decision

Before a clip is laid over the performance, each of its turns is written, for each fade, the way of the uppermost layer under it at the middle of that fade. Where the way of writing changes, between two
fades, the clip is alone and nothing is mixed.

## Consequences

`performance.check` found the fault (`arm_turn`, `wrist`), and nothing in the performance's own words could mend it. The test's body bent its wrists 119 degrees when a clip took its arms from its sides,
and 40 now. Clips that do not fade are not touched.
