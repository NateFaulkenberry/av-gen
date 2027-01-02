# ADR-3399: a shader layer keeps its memory when the size changes

Status: accepted (2027-01-01)

## Context

A shader layer's persistent pass targets are its memory. They were all made again, black, whenever the size the layer is
drawn at changed. Live quality changes that size during a show, and a picture that keeps its state there jumped back to
its start.

## Decision

- When only the size changed (the same shader version), a persistent target whose own size did not change is kept as it
  is: both copies, and which one is current.
- A persistent target whose size did change gets its last frame scaled into the new one, by the nearest texel. Nothing
  in a shader's declaration says whether a target holds a picture or numbers (a `FLOAT` target may be either, and an
  8-bit one may hold cells or flags), and a blend of two numbers is a value the shader never wrote.
- A changed shader starts clean, and a layer that comes back from opacity 0 starts over as before (ADR-3390).

## Consequences

- A picture scaled this way is a little blocky until its own feedback smooths it.
- Scaling down drops texels. Numbers kept at particular texels of a target that follows the output can move or be lost;
  they belong in a fixed-size target.
- The size of an offline render does not change midway, so its pictures are as before.
