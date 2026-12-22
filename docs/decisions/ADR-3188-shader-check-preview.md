# ADR-3188: The shader check is a render job with a probe in front, and its preview is the project's own frame

- Status: Accepted (2026-12-22), eng/shader-layers.
- Code: `src/api/shader_tools.cpp` (`shader.check`), `submitRenderJob` (`src/api/render_tools.cpp`, declared in
  `api/session.hpp`), `RenderRequest::shaderProbe` and `GpuJobOutcome::shaderCheck` (`src/api/jobs.hpp`), the probe's
  place in `GpuJob` (`src/app/offline_render.cpp`), the record's `result.shaderCheck` and error (`src/api/engine_host.cpp`).
- Tests: `tests/rendering/test_shader_layer_tool_gpu.cpp`.

## Context

A compile needs a device, and every GPU job takes the machine's GPU lock (ADR-2159, ADR-2167); a tool body runs on the
host thread and may not hold the lock or block on the GPU. The agent also needs to *see* the layer, and "see" has to
mean the project as it will render, not the layer over a test card.

## Decision

- `shader.check` does the cheap half on the host thread (name, static guard, input values, that a project is open and
  the host can render), stages the source in the session's scratch folder, and submits a capture through the same path
  as `render.capture` (`submitRenderJob`) with one addition: an `amend` step that puts the candidate into the project
  copy the job renders -- in place of the layer of that name, or at the end -- with the given input values. Nothing in
  the session's project changes. The job's record carries `request.shader` {name, stage, source, sha256, inputs}.
- In the job, before the RenderJob is made, `GpuJob` runs the probe (ADR-3187) on the candidate as the offline engine
  loaded it. A failed probe ends the job without rendering: state `failed`, error `INVALID_ARGUMENTS` with
  `details.diagnostics`, `result.shaderCheck` the probe's report. A passed probe goes on to the capture, which draws the
  layer through the ordinary `ShaderStack`; `result.shaderCheck` carries the probe and `outputs[0]` is the preview.
- Defaults for a look rather than a deliverable: width 640, the project's aspect, tier `realtime`, the playhead's time,
  `history: seek`. The preview lands in `<project>/renders/shader-checks/<name>-<n>.png`.
- `shader.add` takes the check's job id, so the bytes it adds are the bytes that were checked (by hash).

## Consequences

- A check costs one capture plus about a dozen tiny probe frames. It queues behind other jobs and waits for the lock
  like any render; during a show it is held.
- The preview is the deliverable's own path (same tier rules, same frame), so what the agent judges is what renders.
- A host that cannot render (no GPU half) refuses `shader.check` with `UNAVAILABLE`, after the static guard has had
  its say; `shader.add` then has nothing to add.
