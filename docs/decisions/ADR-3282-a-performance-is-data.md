# ADR-3282: A performance is data

Status: accepted

## Context

An agent could animate a character by writing Blender code each time. The code would be about controls, solvers and
axes, different for each skeleton, and it would run whatever the text said. What an agent is good at is the acting: what the
body does, when, and why.

## Decision

A performance is a JSON object: its length and one sentence of why, poses with the second each is arrived at, clips from
the project's motions, a path, layers (breath, laughter, trembling) and loose parts. The words are about a body, not a
skeleton: a hand is `on` the belly, weight is on the left foot, a foot goes 0.3 forward. Lengths are metres on a body
with 0.9 m legs and scale with the character.

- `checkPerformance` accepts a closed list of fields. An unknown field, a number out of range or not finite, a clip or bone
  the project does not have, or a list over its limit is refused with its place in the object. What goes on is rebuilt from
  the checked values.
- A finished take is measured by `checkTake`, from the GLB as the engine loads it: feet that slide or leave a declared
  stand, sudden turns away from a `strike`, limbs that change length, skin in the floor, hands that miss, a loop that jumps, a
  clip of the wrong length, joints that differ from Blender's.
- A clean measurement is always given with the sentence that it says nothing about the acting. A body that never moves its
  weight is a note, not a finding.

## Consequences

One performance plays on any inspected character, with the same words. What the words cannot say cannot be animated this
way; the clip helpers of `blender.run` remain for that and for bodies that are not two-legged.

## Tests

`tests/unit/test_performance_format.cpp` (hostile text), `tests/unit/test_performance_check.cpp` (one broken clip for each
finding, on a made-up body).
