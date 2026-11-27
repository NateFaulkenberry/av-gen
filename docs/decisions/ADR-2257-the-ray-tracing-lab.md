# ADR-2257: the Ray Tracing Lab

- Status: Accepted (2026-11-27), eng/hybrid-rt (Hybrid RT H4; spec 02 §6, AUDIT.md §6, STAGE-A-PLAN §11.3)
- Code: `examples/labs/raytracing/` (`build.py`, `cases.json`, the fixtures), `tools/rt_lab.py`, `src/labs/lab.{hpp,cpp}`
  and `src/labs/overlays.cpp` (`LabId::RayTracing`), `docs/raytracing-lab/README.md`
- Tests: `tests/unit/test_lab_registry.cpp` (the registry, the case file parses, the fixtures exist)

## Decision

1. **Where.** `examples/labs/raytracing/` with a `cases.json`, registered as the seventeenth lab (after the Crowd Lab, ADR-2229), so it has the registry
   test and `--lab-case` (the 115 coordinator's placement; it replaces the audit's `examples/rt-lab/`).
2. **Fixtures are generated and committed** (O6): `build.py` writes every scene, project and medium from code --
   primitives, PNGs written without PIL, a Radiance HDR, glTF files with embedded buffers -- and `--check` fails on
   any byte that differs. Nothing third-party.
3. **Sixteen cases**: AUDIT.md §6's fifteen and case 16, the far-fog proof of binding condition 4. Each states its
   question, expectation, camera, second, seed, the arms it renders and one or more numeric checks.
4. **Arms by what a case can compare.** A traced EXR carries no post chain and a raster EXR does, so radiance is
   compared raster against hybrid (the traced surfaces through the raster's post); the trace alone is checked against
   physics (furnace, penumbra, bleed, convergence, BVH reuse) and against the raster only through depth, ids and
   emission.
5. **Two choices measured into the fixtures**: a scene with no light gets the default key light, so the furnace and
   the environment case carry a dark light; the analytic sky lights by default, so every fixture turns it off.
6. **What waits.** Denoised comparisons (case 13) wait for OIDN (H5); many-light convergence (case 4) measures
   correctness only, since importance sampling of many lights is deferred (ADR-2248).
