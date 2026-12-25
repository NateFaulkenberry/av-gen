# ADR-3206: A render says how much its light jumps

- Status: Accepted (eng/light-steps)
- Code: `src/api/light_steps.{hpp,cpp}`, `src/app/render_job.cpp` (`handleFrame`), `src/api/engine_host.cpp`,
  `src/api/render_tools.cpp`.
- Tests: `[light-steps]` in `tests/unit/test_light_steps.cpp`, `tests/unit/test_api_jobs.cpp` and
  `tests/rendering/test_render_job.cpp`.

## Problem

An agent that plans a film cannot watch it. It can look at stills and be told to keep the light calm, but nothing it can
call says whether the light flickers. In a trial the planner believed its film was calm; measured afterwards, the light
stepped more than twice as far as the limit allowed, and once by 16 of 255 in a single frame.

## Decision

`render.start`'s job result has `lightSteps`: `{median, p99, max, over4, largest: [{time, step}]}`. A step is the change
in the mean brightness of the whole frame from one frame to the next, on the 0-255 scale of the picture as written
(every pixel, Rec. 709 weights on the display-encoded values). `largest` has up to five, with the time in the song.

- **Null when there is nothing to measure.** One frame has no steps; 0 would claim it is calm. EXR is the picture before
  the tone curve, so its brightness is not what a viewer sees.
- **A cut is a large step.** The number cannot tell a cut from a flash, so the description tells the reader to check the
  times against its own cuts.
- **It survives a long film.** An answer to an agent is cut above 24,000 characters, and the frame hashes of about 40 s
  reach that. `job.wait` says p99, max and the count in its summary, which is always sent; the render's manifest holds
  the whole field and `output.list` returns it.

The black-frame check already took a rough mean, of the brightest channel at one pixel in 61. That stays as it is: a
sample is enough for "is it black", not for a step of 1 in 255.

## Consequences

- Every pixel of every video or PNG frame is summed once more: 0.12 ms at 1920x1080 and 0.63 ms at 3840x2160 (Apple
  silicon, one thread, a busy machine), beside a hash that reads the same bytes one at a time. The hidden
  `[light-steps-cost]` case measures it.
- It measures light only. An empty picture scores 0, so it is not a measure of quality.
- Small flashes that leave the frame's mean alone do not show.
