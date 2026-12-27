# ADR-3355: A light is drawn with its parameters' final values

## Context

A route on a light's `enabled`, `castsShadow` or `contactShadow` did nothing, in the live view and in renders alike:
the drawn light took the base value, while the parameter itself showed the routed one.

## Decision

The drawn light takes each parameter's final value, the switches included. The save keeps reading base values.

## Consequences

A project that already routes or keys a light's switch now shows it. No project in this repository does.
