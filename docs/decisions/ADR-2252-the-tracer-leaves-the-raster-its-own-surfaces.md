# ADR-2252: in a hybrid job the tracer leaves the raster its own surfaces, and holds out the sky

- Status: Accepted (2026-11-27), eng/hybrid-rt (Hybrid RT H3.1)
- Code: `pathtrace/snapshot.{hpp,cpp}` (`SnapshotOptions::rasterOwnedPassThrough`, `rasterOwnedEntity`,
  `rasterOwnedProcedural`, `Support::Composited`, the Mesh-mode SDFs, `TriangleMesh::pickSpace`),
  `pathtrace/path_tracer.{hpp,cpp}` (`TraceSettings::holdout`, `Framebuffer::coverage` and `roughness`, `pickIdOf`),
  `pathtrace/coverage.cpp`
- Tests: `tests/unit/test_pathtrace_hybrid.cpp` (`[adr2252]`)

## Context

Traced-opaque mode (ADR-2254) hands the raster a traced frame in place of its opaque surfaces, and the raster draws
everything else over it in its own order. Some surfaces are the raster's to draw in that order: blended entities
(the Great Lantern's glass and Neon Dreams' 637 other blend materials), water sheets, grid-styled entities and the
refraction phase. A tracer that also traced them would put an opaque copy under the raster's transparent one.

## Decision

1. **Pass-through.** A hybrid snapshot (`rasterOwnedPassThrough`) leaves out every surface the raster draws itself:
   an entity that is Blend (including a BLEND-exported glass that refracts), water, grid-styled, or refractive and not
   skinned; a procedural that is refractive. One pair of predicates states the split, matching the raster's draw
   lists (`scene_renderer.cpp`). A procedural Blend material is drawn OPAQUE by the raster, so it stays traced, and is
   reported as such. Every ray passes through what is left out, so traced reflections, refractions and GI do not see
   it -- a limitation reported on every hybrid frame.
2. **`Support::Composited`.** A hybrid snapshot reports the raster-owned surfaces, and the scene features the raster
   draws around a traced frame (particles, clouds, the Environments, mesh wire, stars, ribbons, shells, atmospherics,
   distortion, temporal effects, volumetrics), as Composited rather than Unsupported. A trace reports them as before.
   Generators and raymarched SDFs say they are absent from the hybrid too.
3. **Holdout.** `TraceSettings::holdout`: a camera ray that misses contributes nothing (the raster draws its sky
   there). The framebuffer counts each pixel's samples that hit (`coverage`), sums their first-hit roughness, and
   takes depth and id from the first sample that HIT, so a pixel the surface mostly covers has the surface's depth
   even when its first sample missed.
4. **The raster's identifiers.** A traced id is `packPickId` of the object's own list -- entity, procedural or SDF.
   Every hit was tagged an entity before, so a procedural's id named whichever entity shared its index.
5. **Mesh-mode SDFs are traced** as the surface-nets mesh the raster draws, under the object's transform. The
   coverage table said they were traced; nothing traced them. Traced-opaque mode skips the raster's SDF draws, so
   without this they would vanish from a hybrid frame.
