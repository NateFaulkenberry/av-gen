# ADR-2258: the raster's fallback hemisphere is reported by the tracer

- Status: Accepted (2026-11-27), eng/hybrid-rt (Hybrid RT H4, found by the Ray Tracing Lab's case 4)
- Code: `pathtrace/snapshot.cpp` (the "fallback ambient" row), `examples/labs/raytracing/build.py`
- Tests: `tests/unit/test_pathtrace_hybrid.cpp` (`[adr2258]`)

## Context

With no image-based lighting -- no environment map and the analytic sky off -- the raster's lit shader adds a
constant blue hemisphere to every surface (`pbr_shade.wgsl`'s fallback; ADR-1882 made it switchable with
`environment.fallbackAmbient`). It is a shading term, not light: nothing emits it, nothing is shadowed from it. The
tracer, correctly, lights such a scene with its background colour only. The lab's street of point lights read 34%
apart from the raster because of it, and nothing said why.

## Decision

- The tracer reports it: a "fallback ambient" row, Unsupported, whenever the frame has no IBL, the fallback is on and
  no reflection bands replace it. The row names the switch that gives parity.
- The tracer does not imitate it. Emulating an unphysical term would put a light into the trace that no ray can hit.
- The lab's fixtures turn it off, so their comparisons measure the same light in both renderers.
