# ADR-3355: A light is drawn with its parameters' final values

## Context

A route on the intensity of a light that rides a node did nothing, in the live view and in renders alike: the pass that
places the light in the node's frame wrote the authored intensity, position and direction over what the parameters had
just said. A route on a light's `enabled`, `castsShadow` or `contactShadow` did nothing on any light: the drawn light
took the base value. Both read as working from the outside, since the parameter itself showed the routed value.

## Decision

The drawn light takes each parameter's final value. The riding pass places the values already applied, and only puts a
hidden node's light out. The save keeps reading base values.

## Consequences

A project that already routes or keys these on such a light now shows it, so its pictures change: a track that
never had an effect starts to have one. No tracked scene has a light riding a node, but local example scenes that are
not tracked do. A riding light's flicker works for the first time, for the same reason.

The owner approved on 26 December 2026 that two finished films change: Musical Geography and Neon Dreams, with the
lights coming on.

World effects that read a light's place (`lightView`) still read the authored values.
