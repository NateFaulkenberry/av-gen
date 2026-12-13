# ADR-2581: the froxel air can respect the cloud's depth (opt-in `cloudDepth`)

- Status: Accepted (2026-12-12), eng/115-volumetrics-follow-ups (programme 115, Neon Dreams request E-V2)
- Code: `shaders/volume.wgsl` (`froxelAtReach`, `cloudCoverAt`, `froxelComposite`; bindings 8 and 9);
  `rendering/volume_renderer.cpp` (the layout, placeholders, `froxelGrid.z`); `rendering/cloud_renderer.{hpp,cpp}`
  (`drawn`, `airColourView`, `airDepthView`); `rendering/scene_renderer.cpp`; `scene/volumetric_light.hpp`
- Tests: `tests/rendering/test_volumetric_light_gpu.cpp` (`[clouds]`), lab environment e08

## Context

The clouds are composited at the Environment seam, before the volume composite, and the composite applies the grid at
the pixel's scene depth (ADR-2217). At a sky pixel that depth is the grid's reach, so the moonlit air out to 200 m is
added over a cloud 70 m away as if the cloud were not in front of it: air behind or inside the cloud glows as if in
clear moonlight. The Neon Dreams proofs found this below visibility at today's settings, but it changes pixels, and a
film that lights its air harder would show it.

## Decision

1. `environment.volumetricLight.cloudDepth` (default false; parameter `scene/volumetric/cloudDepth`). Off, the composite
   is the one it was.
2. On, and when a cloud was composited this frame, `fs_composite` reads the cloud's resolved colour (alpha = coverage)
   and its march depth (R = the cloud's transmittance-weighted ray distance) at the pixel, bilinear over the march's
   four texels. Where the cloud covers the pixel and lies nearer than the grid's reach, the grid is read a second time at
   the cloud's distance and blended by coverage: `mix(air(reach), air(cloud distance), coverage)`. Where there is no
   cloud the second read is skipped, so those pixels are the same bits as with the option off.
3. The cloud renderer exposes the views its last composite read, and says whether it drew this frame (cleared by the
   scene renderer before the seam), so a stale cloud is never read. With the option off or no cloud, the composite binds
   1x1 placeholders.
4. Not built: the air's own extinction inside the cloud, and the cloud's extinction entering the grid. The coverage blend
   is the cheap, correct-at-the-limits answer (opaque cloud: the air in front only; no cloud: unchanged).

## Consequences

- Existing scenes, Neon Dreams included, render md5-identical: the option is off unless a scene names it. Turning it on in
  a scene is that scene's look call.
- The march depth is at the march's resolution and not temporally resolved, so a cloud's edge can show the march's
  texel size in the air's blend, softened by the bilinear read of the coverage.
