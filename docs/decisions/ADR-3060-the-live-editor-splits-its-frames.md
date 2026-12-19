# ADR-3060: the live editor splits its frames into command buffers, as a render does

Status: accepted (2026-12-18), eng/project-loading

Builds on ADR-2445 (an offline frame is several command buffers), ADR-2463 (a `--capture-ui` run splits), ADR-2472 (the
offline cloud march budget, 2^27 units a buffer), ADR-2710 (a cloud band is cut to 25 ms).

## Context

Opening Neon Dreams in Studio froze the window on a half-drawn frame (the owner's "garbled UI"). Measured 2026-12-18
(`~/Desktop/av-gen-review/124-project-loading/01-measure/`): the editor drew the project's first frames at Ultra, 5120x2754,
one command buffer each, with a cloud march of 7-10 s a frame. macOS aborted one (`kIOGPUCommandBufferCallbackErrorHang`)
and then ignored every later submission from the process (`...SubmissionsIgnored`: 686, 768 and 7,903 in three runs). The
window never recovered, and the run reported "GPU errors: 0". The same open with the frame split (the ADR-2463 path,
forced on) had 0 hangs and a correct UI in every run.

Only the offline paths and `--capture-ui` split. The live editor kept one buffer a frame because a live frame was
assumed to be light, which is true once the ladder has stepped down and false for the frames before it.

## Decision

1. `liveSplitsSubmissions(headless, captureUi, abArmOff)` (`app/render_state.hpp`, pure) decides it: a windowed editor
   splits, a headless run does not (its frames are verified one by one), a `--capture-ui` run does as before.
   `Application` applies it with `SceneRenderer::setSplitSubmissions`, which also sets the offline cloud budget and the
   25 ms band target. Every split buffer is stamped into ADR-2700's ledger, and ADR-3061 checks it.
2. `AVGEN_LIVE_SPLIT_OFF=1` is the measurement arm: the frame as one buffer, as before.

## Consequences

No live command buffer holds more than a pass, or a band of cloud march. Timing the march as a render does cost a light
live frame three times its time (a waited submission costs about 11 ms however little it holds); ADR-3064 times only a
march the work budget bands. Every split buffer is stamped, so ADR-3061 can say which one a hang discarded.
