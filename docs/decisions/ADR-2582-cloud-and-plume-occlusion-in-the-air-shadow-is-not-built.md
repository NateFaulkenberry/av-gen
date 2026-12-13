# ADR-2582: cloud and plume occlusion in the moon's air shadow is written up, not built

- Status: Accepted (2026-12-12), eng/115-volumetrics-follow-ups (programme 115, Neon Dreams request E-V4)

## Context

E-V4 asks that clouds and plumes cut the directional light's shafts in the air (moon shafts in Neon Dreams' reveal). The
air's moon shadow is the surface cascades only (ADR-2214), and the clouds are not in the shadow atlas.

## Decision

Not built in this pass: it is more than half a day. What it needs, so the next pass can start from it:

1. **Where the transmittance comes from.** The froxel inject would multiply the sun's visibility by the cloud's
   transmittance toward the light. The cloud's density is a march over the lobe bins and a 64^3 noise volume
   (`shaders/clouds.wgsl`), 100+ lines of shared WGSL that today binds in a render pass; the inject is a compute pass
   with its own layout (group 0 is the frame group re-bound, ADR-2210). Both the lobe buffer, the bins and the noise
   would join its bindings, and the march's density function would have to be callable from both modules without
   duplicating it (ADR-360: include once per module).
2. **The cheap form.** A coarse analytic transmittance: for each froxel, a few taps along the light direction against the
   lobes' own ellipsoids and their `density`, without the erosion noise. It cuts shafts at the cloud's silhouette
   scale, which is what a reveal needs, and costs a loop over the cell's lobes per light tap. A plume would need the
   same hook on its own field.
3. **The test.** An analytic one: a slab lobe between a light and a froxel, the air's lit radiance against
   `exp(-tau)`, as lab case 201 does for the air.

Neon Dreams' own work-around remains the drawn beams.
