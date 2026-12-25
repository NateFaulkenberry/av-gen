# ADR-3290: a face that moves keeps the shading of what does not

- Status: accepted
- Date: 2026-12-24

## Context

A glTF morph target may leave out its NORMAL offsets, and Studio's own performance files do, to stay small. The importer then made them: the target's
smooth normals less the file's normals. That is right for a mesh whose own normals are the smooth ones. It is wrong for fur, whose cards carry the
normals of the body under them, and for any normal made by hand: at full weight every one of them was replaced by a smooth one, also where the target
moves nothing. A character that opened its mouth changed the shading of its whole coat.

## Decision

The importer compares the smooth normals of the target's shape with the smooth normals of the resting shape, and turns the file's own normal by the same
turn. A vertex whose triangles do not move has an offset of exactly zero. Where the file's normal is the smooth one, the offset is what it was before, so
a keyed simulation plays as it did.

## Consequences

- A face can move without a change anywhere else on the body, with no NORMAL offsets in the file.
- Files with their own NORMAL offsets are read as before.
- Existing models without them can look a little different where a hard or hand-made normal is on, or beside, a part that moves.
