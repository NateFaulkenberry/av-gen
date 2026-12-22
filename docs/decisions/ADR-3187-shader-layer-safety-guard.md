# ADR-3187: The guard on agent-written shader code

- Status: Accepted (2026-12-22), eng/shader-layers.
- Code: `src/shaders/shader_safety.{hpp,cpp}` (the static guard and the line mapping), `src/rendering/shader_probe.{hpp,cpp}`
  (the GPU probe), the probe's place in the render job (`src/app/offline_render.cpp`, `RenderRequest::shaderProbe`),
  the record (`src/api/engine_host.cpp`).
- Tests: `tests/unit/test_shader_layer_tools.cpp` (`[shader-layer-tool][safety]`, `[lines]`),
  `tests/rendering/test_shader_layer_tool_gpu.cpp`.

## Context

A fragment shader with an unbounded loop does not fail. Its command buffer runs until the operating system's GPU
watchdog kills it -- seconds during which the window server shares the stalled GPU, and on a bad day a machine that has
to be rebooted (the GPU wedge of 2026-11-17 was another cause with the same cost). Dawn offers no watchdog and cannot
cancel a submitted command buffer; Tint's Metal backend keeps a loop from being optimised into UB but does not bound
it. An agent writes plausible code quickly and does not always get a loop's exit right. So the code must be bounded
before any GPU runs it, and measured before it joins a project.

## Decision

Three layers, in order; each refuses with the line in the author's source.

1. **The static guard** (CPU, at once, before anything is queued):
   - `loop` and `while` are refused outright.
   - A `for` must be `for (var|let i = A; i <op> B; <step>)` with A and B integer literals or module-scope integer
     `const`s (also `i32(...)`/`u32(...)` of one, and a leading minus), `<op>` one of `<`, `<=`, `>`, `>=` (either side),
     and the step `i++`, `i--`, `i += k`, `i -= k` or `i = i +/- k` with k a literal or const, moving towards the bound.
     The body may not write the counter (`=`, compound assignment, `++`/`--`, or taking its address). One loop runs at
     most 256 times.
   - Work per pixel: each loop counts its trip count times its body's work; a call into a user function that loops
     counts that function's work; sequential loops add, nested ones multiply. Counted from `mainImage` (every pass runs
     it), at most 4096.
   - Private arrays at most 1024 elements; no `@group` / `@binding` and no `var<storage|workgroup|uniform>` in the body.
   - Header: at most 4 passes, no pass target larger than the frame's longer side (checked at 3840x2160 and at 64x36;
     a fixed size at most 4096), at most 2 FLOAT targets, at most 32 inputs, at most 64 KB of source, no NUL.
   - A JSON error in the header is placed by the parser's byte offset (line and column in the source); another header
     error points at the header's first line.
2. **The compile** (GPU, in the check job, `rendering::probeShaderLayer`): the generated module is compiled alone and
   the compiler's messages ("label:L:C: error: ...") are mapped to the author's lines by the prologue rule
   `generateModuleSource` writes on its first line (line L of the module is source line bodyLineOffset + (L - N) - 1).
   A message in the generated wrapper says so and names what usually causes it.
3. **The probe** (GPU): the layer alone, drawn off-screen into a 64x36 RGBA16F target first, each submit waited for
   with a timeout (3 s) rather than forever, then timed at 64x36 and 640x360 (fastest of 3 each). The cost per pixel is
   the difference over the pixel difference, so the fixed cost of a submit-and-wait cancels; the estimate at 1920x1080
   over 25 ms is refused, over 4 ms is a warning. A timeout, a lost device or a validation error is refused. The probe
   runs on the render job's device under the machine's GPU lock, before the preview.

`shader.add` re-runs the static guard on the staged source (the limits are the code's, and the code may be newer than
the check) and requires the check's verdict.

## What is protected, and what is not

Protected:
- An agent-written layer cannot contain a loop the guard cannot bound, so its worst case per pixel is finite and
  small (4096 trips of whatever the body does, per pass, at most 4 passes).
- Its GPU cost is measured before it joins, at a size where even a costly layer finishes quickly, and refused over
  budget.
- A compile error never reaches the project (no magenta stripes in a deliverable), and its message points at the
  author's line.
- The file lands only in `<project>/shaders/`, never over another file, never through a link.
- The same static guard applies to any shader file a restored "shaders" block names that the session has not loaded.

Not protected:
- Work already submitted cannot be stopped: if a layer were to stall the GPU despite the bounds (a driver bug, a
  pathological texture read), only the OS watchdog ends it. The timeout makes the check fail rather than hang the job,
  but the GPU stays busy until the watchdog acts.
- The bound is on trips, not on what one trip costs: a body of very expensive straight-line code is caught by the probe,
  not the guard, and only at the probe's sizes and the defaults of its inputs (an input that makes it slower later, for
  instance an iteration count fed from a `long` input, is not bounded -- such a count cannot be a loop bound).
- Shader files a person edits by hand, the editor's "add shader layer" picker, and hot reload are not checked.
- The estimate is this machine's: a layer at 20 ms here can be over budget on a slower GPU.
