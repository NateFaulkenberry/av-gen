# ADR-364: The viewport kept drawing underneath, and the jobs were not on the destruction list

Status: accepted
Date: 2026-09-19
Branch: `agent/mbackend`
Relates to: ADR-020 (render jobs), ADR-351 (what "offline" already means), ADR-182 (a probe that
cannot fail proves nothing), ADR-225 (a setting the application does not keep is not a setting),
ADR-084 (`canvasRenderScale`, the shape this setting follows)

*Numbered 364 after 361-363 on this branch. Main's high-water mark was 360 when this started and
has since moved; renumber at merge.*

## What the brief asked for, and what was here

> When ANY offline output render begins, the normal interactive viewport renderer must stop
> consuming unnecessary resources. Do NOT merely hide the viewport.

There was **no render state in this program at all.** No enum, no `paused`, no `needsRedraw`, no
idle throttle, no frame limiter. Three behaviours ever shed work: a 50 ms sleep when the window is
minimised (`application.cpp:3476`), a 16 ms backoff on a failed swapchain acquire (`:3670`), and
`PresentMode::Fifo` hardcoded at `gpu/surface.cpp:70`.

An in-app render is pumped from the main loop as `job_->step(4, 0.010)` — four frames or ten
milliseconds per UI frame — while the world goes on being recorded and submitted behind it, into
the same device the render is using.

## The part the brief gets wrong, and why this is a setting rather than a reversal

**That behaviour is deliberate and is advertised.** The Render panel's closing line reads
*"renders load the saved project; the live view keeps playing"*, and for an author iterating it is
the right answer: the render is a background task and the editor stays an editor.

So this is not a bug to be silently corrected. It is **two legitimate answers to one question** and
the program had only ever offered the second. `AppSettings::suspendViewportDuringRender`, **default
on**, because the brief is right about what a final render wants and that is the more common case —
and reachable in one click in Settings › Rendering, because taking the other answer away would be
ADR-225's failure running backwards: a behaviour the application had, and stopped keeping.

It is in `AppSettings` rather than in the project, for `canvasRenderScale`'s reason: it describes
how this person works on this machine, and opening somebody else's project must not change whether
your viewport keeps running.

## The state, and the one invariant written down

`src/app/render_state.hpp` — header-only, no ImGui, no GPU, no engine, for the reason
`output_preview.hpp` is.

```cpp
enum class RenderActivity : std::uint8_t { Interactive, OfflineRaster, OfflinePathTrace };
struct ViewportPolicy { bool drawWorld = true; bool drawUi = true; };
constexpr ViewportPolicy viewportPolicyFor(RenderActivity, bool suspendSetting);
```

Not called "offline". ADR-351 already spends that word on `QualityTier::Offline` and on the
ADR-020 batch pipeline, and a third meaning in a state enum is the collision that ADR exists to
prevent. This says what the program is *doing*.

`drawUi` is **always true** and a test asserts it for all six combinations. Progress and Cancel live
in the interface, and a render that cannot be stopped because the UI stopped being drawn is a worse
failure than the one this file fixes. The field exists so that invariant is somewhere a change has
to argue with, rather than being true by accident.

The path tracer suspends the viewport too, which is worth stating because it is tempting not to:
the tracer is CPU-only, so there is no GPU contention — but it takes every core it is given, and the
world's per-frame CPU work is the largest thing competing with it.

What is skipped is the world: the scene pass, the post chain, the debug geometry, and the
`transformHistory_` record that reads a frame which was not rendered. The clear, ImGui and the
submit all still happen. The canvas therefore shows the last frame before the render began, and the
panel says so rather than letting a stale picture be mistaken for a live one.

## The evidence, in the product and not only in a test

ADR-182 and the lesson of the four subsystems built, tested and unreachable: **a test that
constructs the objects shares the product's blind spot.** So the count of frames the viewport did
not draw is in the Render panel, under both renderers' progress lines, and on the log at each edge.
A suspension that is switched on and reports zero skipped frames is a suspension that is not
happening, and a person can see that rather than having to trust it.

Measured, on this machine, `examples/chamber/chamber.json` at `--render-in-app --frames 400`:

| arm | `viewport: suspended` | frames not drawn |
|---|---|---|
| setting on (default) | yes | **307** |
| setting off (the control) | **no line at all** | 0 |

The control was run by flipping the key in the real settings file and restoring it afterwards; the
file's SHA-256 is unchanged.

## And the crash the control arm found

The control arm exited **139**. So did the arm, once `--frames` was small enough that the render was
still in flight at exit. The report:

```
EXC_BAD_ACCESS ... possible pointer authentication failure
avgen::gpu::Context::waitFor
avgen::gpu::ReadbackRing::~ReadbackRing
avgen::app::RenderJob::~RenderJob
avgen::app::Application::~Application
```

`Application::~Application` carries an explicit, commented destruction order — *"UI before GPU
context, renderer before context, window last"* — and `job_` and `ptJob_` were **not on it**.
`unique_ptr` members destroy in reverse declaration order; `job_` is declared at `application.hpp:346`
and `context_` at `:394`, so the context went first and the readback ring then waited on a Dawn
instance that no longer existed.

**It reproduces on a pristine `main` build at `1cdfb84a`, so it is not this branch's.** It is fixed
here anyway, because this is the list whose comment claims to own destruction order and because the
brief asks in terms for cancellation to shut the renderer, the encoder and the background jobs down
cleanly. Three runs of three, exit 0, where three of three were 139 before.

## What is not done

The viewport is suspended, not throttled. The UI still runs at vsync while a render goes, which
costs an ImGui pass and a present per frame. That is deliberate — progress that updates once a
second reads as a hang — but if it ever shows up in a measurement, a frame cap while suspended is
the next lever and it is not pulled on a guess.

`engine_->update` is also **not** suspended. It drives the transport and the audio, and stopping it
would freeze playback under somebody who only wanted a render in the background. The scene work
inside it is real cost and is the obvious next candidate; it needs a measurement first, and the
machine has two other agents on it.

## Amendment (2026-12-20, eng/create-inspect-sync): only the operator's own render suspends the viewport

**What happened.** In a real Studio run Create's engine agent placed two large models (about 40 MB each, 2048 px
textures) and the owner, looking at Inspect, saw nothing for about five minutes. The viewport's texture cache
files (`.avgen/gpu-textures/*.astc`, ADR-3124) all appeared in the 25 seconds after the review renders finished. The
cause: Studio chose `RenderActivity::OfflineRaster` when ANY job was in the host's loop (`EngineHost::jobInLoop`),
and an agent's renders and Create's review renders (ADR-2277) are host jobs like the Render panel's. With
`suspendViewportDuringRender` on (the default) the world was not drawn, and a model is loaded and its textures
uploaded inside the world draw (`SceneRenderer::render`), so nothing a tool placed during those renders reached the
viewport until the last one ended. The E2E `regress.agent-model-shows-during-render` showed it: 0 world frames in 2.8
s after the model appeared, viewport suspended.

**Decision.**

1. `EngineHost::operatorJobInLoop()` is the operator's own job (Studio's Render panel and queue, the `local` jobs). Only it
   is `RenderActivity::OfflineRaster`, and only it is subject to `suspendViewportDuringRender`.
2. A job anyone else asked for (an agent, Create's review set, any API client) is the new `RenderActivity::ApiRaster`:
   the world is still drawn, at a reduced cadence of one frame per `kReducedDrawIntervalMs` = 125 ms (8 fps).
   8 fps leaves nearly all of the device to the render (a full-rate viewport is the cost this ADR removed), and still
   gives eight chances a second for a newly placed model to load and for compressed textures to swap in. A frame that
   is not due leaves the last picture on the canvas and is not counted as suspended; the interface still draws every
   frame.
3. Job submission is unchanged; only the viewport's frames are fewer. The scene list never depended on the draw.

Tests: `test_render_settings.cpp` (the policy and the cadence), `test_api_jobs.cpp` (`operatorJobInLoop`), E2E
`regress.agent-model-shows-during-render`.

## Amendment (2026-12-22, eng/capture-no-freeze): a render nobody at the editor started never holds the frame

**What happened.** The owner: "the orchestrator just captured a few frames and every time it was rendering the whole app
froze up til it was done". The amendment above kept the viewport drawing at 8 fps for an agent's render, but the frame
loop itself stopped: Studio steps the host's jobs once per UI frame (`EngineHost::stepJobs`, about 10 ms a slice), and
a slice was not 10 ms. The one step that found a capture at the front of the FIFO loaded the snapshot into a fresh
Offline engine, built two `SceneRenderer`s (the warm-up's and the job's), rendered and read back the two warm-up frames,
and played the seek pre-roll, all before it returned (`EngineHost::stepJobs` -> `GpuJob::start` -> `RenderJob::start`);
the first frame then waited for its compiled-materials variant (`CompiledMaterialVariants::waitUntilReady`, a sleep
loop), the history kept two discarded frames in flight and waited on the older, and `finish()` waited for the queue
and slept up to 200 ms for timestamps. Measured with the new E2E `regress.capture-keeps-ui-responsive` (two 1920x1080
offline captures by the orchestrator, one played from 0 to 6 s, one sought to 10 s, while the person types): 34 UI
frames in 2.0 s, mean 57.7 ms, p95 350 ms, worst 673.5 ms, a typed letter in the box after 673.5 ms (load average 75).
With the pipeline cache cold (a scratch HOME: the first capture after a build) one UI frame took 28 s, and `sample`
put 98% of the main thread in `GpuJob::start` -> `RenderJob::start` -> the warm-up's `renderToImage` -> a pipeline
compile wait (`gpu::compileRenderPipeline` -> `waitTicking`).

**Decision.** A job the operator did not start yields to the frame (ADR-2159's amendment has the mechanics):

1. Its snapshot loads on a worker thread (`EngineHostOptions::prepareOnWorker`), polled by the step.
2. Its start is a stage per step (`RenderJob::startSlice`): each renderer's init a quarter at a time
   (`SceneRenderer::initPart`), the warm-up's frames submitted and polled rather than read back, the seek pre-roll's
   frames rendered by `step` like a `Play` history.
3. At most one of its frames is on the GPU when the next is submitted, so a frame of the window's queues behind at most
   one of the job's; every wait is a poll, retried within the slice and otherwise left to the next step.
4. A compiled-materials variant's pipelines are kept alive process-wide (`gpu::retainPipeline`, the newest 128), so the
   next capture of the same project gets Dawn's identical pipeline at once instead of compiling it while the frame
   waits.

The operator's own render (the Render panel, `--render`) is unchanged: it suspends the viewport and blocks as before.
After: the same E2E, 127-241 UI frames over 2.1-2.9 s, mean 11-16 ms, p95 26-36 ms, worst 66-88 ms, every letter in
the box within 45-74 ms and one frame (load average 6-127, other agents' builds). The worst frames are one job step
(about 30 ms under that load: a renderer init part, the warm-up's engine update, a frame's encode) plus the window's
own frame and its wait for a drawable behind the job's frame on the GPU.

**What is not fixed.** One frame of the job is still one GPU submission: a frame of the window can wait behind one of
the capture's frames on the GPU (40-50 ms for the E2E fixture at 1920x1080 offline; a scene whose offline frame takes
400 ms stutters the window at that cadence while it renders). And a pipeline compiled for the first time in the
process (a cold Metal cache after a build) is still waited for inside the frame that first draws with it.

Two E2E tests had leaned on the freeze: `regress.agent-model-shows-during-render` now cancels its 4K sequence and waits
for the host's loop to empty (its renders used to finish inside the frozen frames; left running they filled the API
queue and the next tests' captures were refused `Busy`), and `regress.clip-review` waits for its clip's job to succeed
and its card to show the thumbnail before clicking it (the card is in the rail while the clip still renders).

Tests: E2E `regress.capture-keeps-ui-responsive` (failed before the fix: worst 673.5 ms), GPU `[capture-freeze]` in
`test_engine_host_gpu.cpp` (a yielding job writes the blocking job's frames byte for byte), CPU `[capture-freeze]` in
`test_api_jobs.cpp` (the load runs off the host thread).
