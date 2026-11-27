# ADR-2253: emitters are chosen by their estimated power

- Status: Accepted (2026-11-27), eng/hybrid-rt (Hybrid RT H3.1; the ADR-2178 handoff)
- Code: `pathtrace/snapshot.{hpp,cpp}` (the emitter weights, `SnapshotOptions::emitterPowerWeighting`)
- Tests: `tests/unit/test_pathtrace_hybrid.cpp` (`[adr2253]`), `tests/unit/test_pathtrace_mis.cpp`

## Context

ADR-2247 chose an emitter group by its area. In Neon Dreams most emitting area is dim or dark: a window program
lights one pane in several, and a dark sample still costs a shadow ray. The ADR-2178 handoff asked for power.

## Decision

- A group's weight is its area (ADR-2247's, approximate for a scaled copy) times an estimate of its mean emitted
  luminance: the emission `shadeSurfaceMaterial` gives a light sample (textures, program, instance lanes, emission
  lanes) at stratified triangle centroids, 16 for a mesh and 4 for each instanced copy.
- A program-driven group is estimated per copy like any other, rather than kept at area weighting as the plan said:
  a copy's lanes and its program's instance inputs are what make copies differ, and the estimate reads both.
- A group whose sampled points are all dark keeps a floor, 1% of the mean lit luminance per unit area. A program can
  light a point the estimate missed, and a zero weight would leave that emitter to BSDF rays alone.
- The density stays exact for any weights (`emitterAreaPdf` reads the weight), so the estimator is unbiased either
  way. `emitterPowerWeighting = false` is the control arm. The test holds light-only, BSDF-only and MIS within 4%, and
  the area-weighted image within 3% of the power-weighted one.
