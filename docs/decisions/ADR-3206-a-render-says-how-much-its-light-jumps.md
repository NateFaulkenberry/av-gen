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

## Addition, 2026-12-29: how often the light repeats

**Problem.** An agent built a "travelling wave": ten places on one signal of the music's low hits, each 0.25 s later than the
last. The hits were 0.25 s apart too, so every place lit on every hit and all of them flashed together. The person saw "a
bunch of lights flickering". The render's own report passed it: median light step 0.09, 99th percentile 2.4, and at most 7% of
the picture changing in one frame. `lightSteps` and `pictureChange` both measure the size of one step, and a soft rise over
four frames takes small steps however often it comes back.

**Decision.**

- `render.start`'s result has `lightRepeats` beside `lightSteps`, carried the same way: `{share, perSecond, start, end, over,
  limit}`. The picture is cut into 16 blocks across. A block has a top when its brightness rises and falls by at least 6% of
  its own average (and 2 of 255). `share` is the most blocks, in percent, with two tops a second or more in any 2 s.
- **Above 20% it is called flashing**, in the job's summary and among the render's `warnings`. It is a warning, not a refusal:
  a camera flying fast past bright things, or a storm that is meant, does it too.
- `footage.look` takes `light`, and measures any clip in the project the same way. It also draws the light over time: a wave is
  a slanted line, flashing is upright stripes. With `areas`, places in the order in which they should light, it says whether they
  do ("in turn", "together", "no clear order").
- The engine already had the trigger that waits: `envelopeRefractoryMs` and `envelopeRearm` (ADR-1574). The direction skill
  now names them, with one example in numbers, and a test plays that example.

**Where 20% comes from.** Films whose verdict was known before the measure was made:

| Film | Verdict | Share |
|---|---|---|
| The wave above | a person: "flickering" | 72% |
| A scene's old music responses | a person: "glitchy" | 100% |
| The same scene, planned with the skill | a person: approved | 0% |
| Another scene, before and after | a person: flickers, calm | 69%, 0% |
| Three clips of a third scene, before | flickering by the light steps | 14%, 36%, 33% |
| The same three, after | calm by the light steps | 4%, 4%, 22% |

The last one is just over the limit for 2 s of its biggest moment. The skill asks for 10% or less.

**What it does not see.** Sparkle smaller than a block, a change of colour at the same brightness, and whether the light has
anything to do with the music.
