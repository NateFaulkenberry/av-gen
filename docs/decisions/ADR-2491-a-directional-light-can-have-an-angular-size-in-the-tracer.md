# ADR-2491: a directional light can have an angular size, and the tracer softens its shadows by it

- Status: Accepted (2026-12-11), eng/115-hybrid-shots (115, the whole-film hybrid render of Neon Dreams). The owner chose
  Neon Dreams' 1.5 degrees from the stills in `115-parallel-engine/20-hybrid-rt/13-hybrid-shots/` (2026-12-11).
- Builds on ADR-351 (the path tracer's lights), ADR-2248 (the per-light loop), ADR-2259 (denoised hybrid).
- Code: `src/scene/scene_types.hpp` (`PunctualLight::angularRadius`), `src/scene/composition.cpp` (the `angularRadius`
  key, degrees), `src/api/schema_types_scene.cpp`, `schemas/avgen-scene.schema.json`, `src/pathtrace/lights.cpp`
  (`sampleLight`, the directional cone), `src/pathtrace/snapshot.cpp` (the capability note),
  `examples/neon-dreams/build.py` (the moon)
- Tests: `tests/unit/test_pathtrace_materials.cpp` (`[adr2491]`), `tests/unit/test_volumetric_light.cpp` (`[adr2491]`)

## Context

The H7 evaluation reported that the hybrid's "small lights cast hard shadows" and asked to soften them while keeping the
neon glow. Reading the tracer showed otherwise. The next-event loop shadows a light only when it `castsShadow`, and all
of Neon Dreams' 210 point lights and 12 spots have `castsShadow: false` (in the raster too). The one shadowing light is
the **moon**, a directional light 12 degrees above the horizon, which the tracer samples as a perfect direction. Its
shadows are the long, parallel, razor-edged ones across the wet deck in H7's beams crop: railings and lamp posts, all
one way. The raster softens the same shadows with PCSS (`softness`), so the hybrid read harsher than the raster.
Emissive geometry (lamp heads, lanterns, signs) is sampled over its area and already shadows softly. A moon-shadow-off
still (`beams-hybrid-moonoff`) confirms the source.

## Alternatives considered

1. **Give the point lights a radius (sphere lights).** Changes nothing about the shadows seen: the point lights cast
   none. Turning their shadows on would add about 200 shadow rays per hit and a look the raster never had.
2. **Map the raster's `softness` onto a traced cone.** `softness` scales a shadow-map filter width in texels, not an
   angle; any mapping is arbitrary, and the default 1.0 would change every existing traced directional shadow.
3. **A directional light's angular radius, read only by the tracer, default 0** (chosen).

## Decision

- `PunctualLight::angularRadius` (radians; the scene file's `angularRadius` is in degrees, 0-45, as the cones are).
  Absent or 0 is a perfect direction, as before. It is written back only when set.
- `sampleLight` samples a directional light with an angular radius uniformly over its cone (uniform in solid angle),
  with the two random numbers the loop already draws for every light. It stays a delta light for MIS (no BSDF ray can
  find it) and every sample carries its whole illuminance, so the light's brightness is unchanged. Only the shadow edge
  changes: the penumbra is about the blocker distance times twice the angle. At 0 the direction is untouched bit for bit
  (tested), so every existing traced image is unchanged.
- The raster ignores it. Its penumbra stays `softness`'s (ADR-034); raster output is unchanged.
- The capability report counts directional lights with an angular radius under their own note.
- Neon Dreams' moon gets 1.5 degrees (the real moon is 0.26): at a lamp post's 14 m shadow the edge widens to about
  0.7 m, close to the raster's softened moon shadows. The owner chose it over 0 and 3 degrees from the stills.

## Measured (2026-12-11, 1080p, 16 samples, 3 bounces, denoised; `13-hybrid-shots/stills/`)

- Moon shadow off at beams: every hard shadow on the deck goes, the point lights' and spots' light stays. The moon was
  the source.
- Beams (the Steps, the clearest case): at 0 the railings, lamp posts and the crowd lay long razor-edged shadows across
  the deck; at 1.5 degrees they keep their shape near the contact and fade along their length, about as the raster's do;
  at 3 degrees most of them are gone. Quay and band change little: few moon shadows fall in those frames.
- Trace time per frame is unchanged (beams 17.9 / 17.7 / 17.9 s at 0 / 1.5 / 3 degrees; band 24.0 / 24.1 / 24.6 s; quay
  45.7 / 50.6 / 41.8 s, inside the ±25% run-to-run spread H7 measured).

## Consequences

- Penumbra noise is per-sample; at 16 samples the denoiser smooths it (the stills are denoised).
- The neon glow is untouched: emission, bloom and the emissive sampling are not involved.

## Revisit triggers

- A scene that wants traced shadows from its small lights (then a point light's radius for the tracer is the next step).
- A raster that wants the same physical angle (PCSS driven by `angularRadius` instead of `softness`).
