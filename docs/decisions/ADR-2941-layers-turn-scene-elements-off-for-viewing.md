# ADR-2941: Layers turn scene elements off for viewing only

Status: accepted

## Context

The Draft view's `Hidden` treatment was implemented by clouds, shadows and motion blur only, and only acted while the
view was Draft. Looking at a scene with the fog or the clouds out of the way meant editing the scene.

## Decision

`view.set_mode` takes `hidden`, a list of feature ids that are drawn as `Hidden` in either view. `view.get_state` reports
`present` (the declared features the open scene has) and `hidden`. It is session-only: nothing is written to the project
and nothing enters history. It is refused while an audience is watching, and cleared when a project is closed.
Volumetric fog, particles, water and the sky effects (atmospherics) now implement `Hidden`; hiding only skips drawing,
so the simulation, the clock and the audio are unchanged. Astral, the ecosystem, the crowd and the city do not offer it:
their encode step also advances their simulation.

Inspect's Layers panel lists the hideable features the open scene has, one checkbox each, and Show all.
