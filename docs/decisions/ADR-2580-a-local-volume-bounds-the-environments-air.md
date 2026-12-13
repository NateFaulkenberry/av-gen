# ADR-2580: a local volume bounds the environment's air to a box or an ellipsoid

- Status: Accepted (2026-12-12), eng/115-volumetrics-follow-ups (programme 115, volumetrics B3 / Neon Dreams request E-V3)
- Code: `scene/volumetric_light.hpp` (`VolumetricRegion`, `volumetricRegionWeight`); `shaders/volumetric_light.wgsl`
  (`vlRegionWeight`, `vlDensityAt`); `rendering/volumetric_light_renderer.cpp` (the uniform block);
  `rendering/volumetric_light_medium.cpp` (`airDensityAt`, the CPU twin); `scene/composition.cpp` (parameters, save,
  load); `rendering/scene_renderer.cpp` (surface fog and the particle estimate); `api/schema_types_scene.cpp`
- Tests: `tests/unit/test_volumetric_light.cpp` (`[region]`), `tests/rendering/test_volumetric_light_gpu.cpp`
  (`[region]`), lab environment e07

## Context

The environment's air is one height layer (ADR-2211): constant below `fogHeight`, unbounded below it and out to the
grid's reach. A scene that wants haze on a stage and clear air beyond it (Neon Dreams' stage haze, which also filled the
cloud sea below) could only stack a dense layer and accept that it fills everything under its top.

## Decision

1. `environment.volumetricLight.region` bounds the air to `{shape: none | box | ellipsoid, center, halfExtent, edge}`.
   `none` is the default and the unbounded layer. The grid's injection multiplies the density the height layer, noise
   and horizon growth give by the region's weight (1 inside, 0 outside, a smoothstep over `edge` metres inward; 0 is a
   hard edge). Every term that follows the density (in-scattering, shadows, emission, extinction) follows the region.
2. `shape` is scene data. `center`, `halfExtent` and `edge` are parameters
   (`scene/volumetric/region/center`, `.../halfExtent`, `.../edge`), so a pocket can move and breathe.
3. The weight is one function on both sides: `volumetricRegionWeight` and its WGSL twin `vlRegionWeight`, and
   `airDensityAt` (the CPU medium) applies it too. A box's signed distance is the largest per-axis excess; an
   ellipsoid's is `(|d / h| - 1) * min(h)`, which is exact on the axes and an approximation between them.
4. With a region and volumetric lighting active, the surface fog beyond the grid's `distance` and the particle fog
   estimate carry no unbounded air (their extinction is 0): the air a region bounds is the grid's, and the region
   belongs inside `distance`. A scene without a region leaves both exactly as they were.
5. Without a region the shader path, the uniform values that matter and every pixel are what they were (checked by
   md5 against main on five scenes and Neon Dreams).

## Consequences

- Placed media (fog banks, tornado, vortex) still do not feed the grid and are unaffected; a region bounds the
  environment's own air only. Letting a placed bank light and shadow through the grid is still B3's other half.
- A particle inside the pocket is not dimmed by the pocket's air (the estimate is off with a region). Small at the
  densities a stage haze uses.
- An ellipsoid's soft edge is slightly narrower than `edge` off the axes.
