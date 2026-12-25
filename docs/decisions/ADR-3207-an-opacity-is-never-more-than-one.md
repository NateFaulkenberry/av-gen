# ADR-3207: An opacity is never more than one

- Status: Proposed (fix/leaf-opacity): it changes how shipped scenes look, so it waits for the owner's review.
- Extends: ADR-370 (the leaf card).
- Code: `shaders/particles.wgsl`, `fs_particle`.
- Tests: `[adr3207]` in `tests/rendering/test_leaf_particles_gpu.cpp`.

## Problem

Green lights flashed among falling coral petals, each for one frame. A leaf's coverage is up to 1.35 along its middle, so
that the rib shows, and the shader used that number as the opacity. Alpha blending weighs what is behind a particle by
1 - opacity. At an authored opacity above about 0.74 the rib passes 1, that weight is negative, and the background is
subtracted. Behind something much brighter than the leaf the light goes below zero.

A tone curve does not expect that. The filmic curves draw it as a black slit. The neutral curve adds an offset that grows
with the square of the lowest channel, so a strongly negative coral comes out as a bright green, and bloom and defocus
spread it into a glowing disc.

## Decision

For an alpha-blended particle the opacity is `min(coverage, 1)`, and the colour is multiplied by `max(coverage, 1)`.

- What the particle adds to the picture is what it added before, so the rib is as bright as it was.
- What it takes from the background stops at all of it.
- At or under 1 the multiplier is exactly 1: those pixels are the same to the bit.
- Additive particles never weigh the background and are untouched.

The tone curves keep their behaviour for negative input. Nothing should send them any, and a clamp there would hide the
next fault like this one.

## Consequences

- Scenes with leaves, snow or ash above 0.74 opacity change where a rib crosses something brighter: the dark line along
  it is gone. In the shipped scenes the largest change is in the tree island, where leaves before the green glow made
  small false-green spots; snow, pollen and ash change by a few levels.
- An authored opacity over 1, on any particle shape, now brightens the colour in the same way.
