# ADR-3051: How the organising pass groups parameter tracks and routes

Status: accepted

## Context

The organising pass is the default for agents (ADR-2972). Parameter tracks and routes now have rows (ADR-3050), so a
request that keys parameters or adds routes must end with them grouped too. Neon Dreams shows the scale it has to work
at: 800 tracks under a few dozen node families.

## Decision

`seq::defaultItemPlan` groups only the parameter tracks and routes that the request added:

- **Parameters.** Tracks go under a top-level "Parameters" group, one child group per part of the scene. The child is
  named from the first path segment: `nodes` becomes "Node motion", `material` "Materials", `fx` "Effects", and anything
  else is title-cased ("camera" becomes "Camera", "clouds" becomes "Clouds"). When one part has more than 12 new tracks,
  they are split again by the first word of the second segment ("Walk A", "Nd Sign", "Glow"), but only where that
  inner group would hold at least two.
- **Routes.** Routes go under a top-level "Routes" group, one child per signal family: the second segment for `stem.`,
  `role.` and `audio.` sources ("Kick", "Bass", "Drums"), and otherwise the first ("Response", "Timeline"). A family
  with one route stays directly in "Routes".
- "Parameters" and "Routes" are folded when the pass makes them. They are not folded again when the pass finds them.
  They take palette colours like any top-level group it makes (ADR-3013).
- An existing group of the same name is reused only when it already holds parameter tracks or routes. Then an owner's
  "Kick" group of drummers is never filled with kick routes. A group the person arranged is never changed (ADR-2972).
- The pass is the agent request's own undo step, as before.

## Consequences

- One request that keys a hundred lights ends up with one folded row under the actors, not a hundred rows.
- The naming is a fixed function of the keys, so the same request always groups the same way. A name nobody likes is
  renamed like any other group.
