# ADR-3285: Characters who act together are made together

Status: accepted

## Context

Two takes made apart cannot touch: neither knows where the other's hand is, and each body has its own size, reach and thickness of hand. Aiming wrists at
one point leaves a gap between thin hands and puts thick ones inside each other.

## Decision

`performance.build` takes a `cast` of two to four characters, a `place` for each on one stage and the `meets` of their hands.

- One Blender run performs all of them on one clock. A meeting is one point, one palm direction and one span; each hand is brought there with its own palm
  and thickness, and then the two are moved until their skins touch, at most six times. The best try is kept.
- Each character gets its own take, all with the same number, each recording the whole stage. Either all are kept or none.
- `measurePalms` measures the meeting again from the finished GLBs as the engine loads and skins them, on every frame from its first to its last second: how far apart the
  two skins are, and how deep one is in the other. More than the contact log's own tolerance (ADR-3284) is the finding `meet`, in every take of it.
- A model with fur or cards names the meshes that are skin once, at `character.inspect`.
- `performance.actor` puts the stage, not the character, at `position` and `heading`, gives the contacts to the actor of the hand named first, and
  refuses when the other's published take is not the one made with it.

## Consequences

The takes are ordinary: each plays alone, and is published in its own character's file. A meeting is right only when all are placed by the same call and none is moved
afterwards; the contact log says so when one was. Hands only: a hug or a held object needs more than a point, and is not covered.

## Tests

`tests/unit/test_performance_check.cpp` (palms that touch, stay apart and go in), `tests/unit/test_character_lane.cpp` (a cast through build, publish, actor
and the engine's contact log), `tests/integration/test_character_lane.cpp` (real Blender, made-up bodies).
