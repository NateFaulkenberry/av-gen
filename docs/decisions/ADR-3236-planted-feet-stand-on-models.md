# ADR-3236: Planted feet stand on models

Status: accepted (the owner, from stills)

## Context

A foot layer driven by the ground asked the terrain only. On imported ground, or on a rock, a planted foot stood on the
terrain under it or was not planted at all.

## Decision

- A foot asks the terrain and the models that stay, and stands on the higher. Only what is below its knee counts: more
  than that is a wall, not a step.
- Where no terrain answers under a body, a model within that reach is its ground, so its foot layers act. For a body an actor performs that happens only where its cue says its feet follow the ground (ADR-3280).
- Only layers that were already authored with `"drive": "ground"` are affected. No layer is added, and the body's own
  height is not changed.
- A scene with such layers sets up the contact world even without a plant, because that is what knows the models.

## Consequences

- Scenes with foot layers near rocks or imported floors draw some feet higher than before.
- A model that moves is not stood on, and water is not.
