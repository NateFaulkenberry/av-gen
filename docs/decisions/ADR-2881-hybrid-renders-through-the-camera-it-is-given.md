# ADR-2881: `--hybrid` renders through the camera it is given

Status: accepted (2026-12-17), eng/engine-followups-1217

## Context

`avgen --hybrid ... --camera-pose ...` (and `--camera <name>`) parsed the camera and then dropped it: `runHybridCommand`
built its `RenderSettings` from the engine's render block and copied every other option onto them, but not `options.camera`.
`--render` does (`s.camera = q.camera`, ADR-2206, ADR-2231) and `RenderJob::start` pins whatever the settings carry. So every
hybrid frame went through the film's camera whatever the command line said, and the log never said "render: through pose".

## Decision

1. The settings of a hybrid run are built by `hybridRenderSettings(options, base, traceSeconds)` (`app/hybrid_cli.hpp`), which
   is the old inline block moved into a function and given `settings.camera = options.camera`. `runHybridCommand` calls it.
2. `tests/rendering/test_hybrid_settings.cpp` (in the render test binary: the CPU one links no WebGPU header) checks the settings carry a pose and that an unset camera stays the film's, and the
   range rule (`--range`, else one frame at `--pt-seconds`, else the trace block's time) with supersampling forced off.

On main (before this change) the test does not compile: there is no function to call, and the line it checks is the missing one.
With the function but without the `settings.camera` line the first case fails on `CHECK_FALSE(settings.camera.film())`.

## Consequences

`--hybrid --camera-pose` renders the pose. Nothing else changes: a hybrid run with no camera flag has a film camera, as before.
