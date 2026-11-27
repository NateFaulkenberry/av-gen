# ADR-2202: the clouds' Draft stand-in is a flat layer behind the Environment seam

- Status: Accepted (2026-11-26), eng/115-draft-renderer (115 Stage B item 3; Draft addendum §5.2 "Clouds")
- Builds on ADR-2200, ADR-2100 (Cloud Environment v2), ADR-2101 (the relief sea), ADR-2134 (the cloud levers).
- Code: `shaders/clouds.wgsl` (`fs_clouds_standin`); `src/rendering/cloud_renderer.{hpp,cpp}` (the declaration: default
  StandIn, Full|StandIn|Hidden; the `clouds-standin` pipeline built with the march; `encode` honours the treatment).
- Tests: `tests/rendering/test_draft_view_gpu.cpp` (`[adr2202]`).

## Decision

1. **StandIn** replaces the march with one fragment per march pixel: the ray meets the sea's mean surface once; the
   sea's relief, evaluated at one octave, breaks the authored coverage; the colour is the authored ambient (bottom to
   top by which side of the layer the camera is) plus a share of the key light; the moon's halo is kept. No light
   march, no lobes, no wisps, no beams' air. It writes the march's own targets, so the temporal resolve and the
   composite run unchanged.
2. **Hidden** records nothing: the frame is the scene without clouds ("a skip that is not delete the block").
3. Both are compiled with the march at load (`createPipelines`), so the first switch compiles nothing.
4. A change of treatment drops the cloud history once (the march and the stand-in must not blend).
5. It is a pure function of the scene, the time and the camera. Full is unchanged (the same pipeline, the same
   uniforms).

## Consequences

- The stand-in keeps the composition, not the look: lobes and the vortex column are not drawn. The badge says
  "Clouds: flat cloud layer". Lobes as height-fog tints are left for later.
