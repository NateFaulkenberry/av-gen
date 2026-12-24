# ADR-3274: a render answers for its own GPU errors, and no command buffer outruns the GPU

Status: accepted (2026-12-23), fix/gpu-big-frames

Builds on ADR-2131 and ADR-2700 (every buffer is proved), ADR-2701 (what a discarded buffer costs), ADR-2710 (the cloud
march is cut to a time), ADR-3060 and ADR-3061 (the live editor splits and checks its frames).

## Context

Two failures on one day in Studio, on a project with no clouds.

1. macOS discarded one buffer of the window's own frame ("Impacting Interactivity"), ten seconds into a profile running
   in a process of its own. The window went on drawing and nothing after it was ignored, yet every render of that
   session failed at start, down to 320x180: `SceneRenderer::initTail` failed when the device's lifetime error count was
   above zero, and the window's frame had put it at one. The sky's lighting build and the render job's completion made
   the same comparison.
2. Later, in a new process, a 3840x2160 still was stopped by macOS with a timeout, a second buffer went the same way
   seven seconds after, and from the next second every submission was ignored: the window went black and the session was
   over. The project's render block had a supersample of 2, so the still was drawn at 7680x4320, four times the pixels
   its caller had asked for, and neither the job record nor the error said so. A frame was submitted in pieces, but only
   at six fixed boundaries between passes; the one pass cut by time was the cloud march, and this scene has no clouds.
   Which pass overran is not known: the frame's own stamps never came back.

## Decision

1. `gpu::ErrorWindow` (`gpu/error_tally.hpp`) is the errors raised since a piece of work began. Renderer init, the sky
   build and the render job each open one; none compares the lifetime count with zero. A window frame that did not run
   is counted apart (`ErrorTally::windowAborts`): it stays in the run's total and its exit code, and no render beside it
   fails for it. A test reads the sources and holds the rule; the exit codes of whole-process runs are the exceptions.
2. **Passes are cut by time** (`gpu::WorkSlicer`, `gpu/slice_plan.hpp`). Each render pass whose cost grows with the
   picture goes through `gpu::encodePass`. The cost of every pass is learned under its label. A pass predicted cheap is
   drawn as it always was, one pass in the frame's encoder. A pass predicted over 40 ms is drawn in bands of rows under
   a scissor, 25 ms each, every band submitted, waited for and proved by a stamp. The first band keeps the pass's load
   operations and the others load what is there. A pass that was never measured, and is over 65,536 pixels, starts with
   a thin band whose time decides the rest. Bands are a multiple of 8 rows, so no 2x2 derivative quad is split; no pass
   reads its own target, so a band cannot see its neighbour. Cheap work gathered in one encoder is submitted, without a
   wait, when its predicted sum passes the limit.
3. **The live window** uses 60 ms bands above 90 ms, since a wait costs about 11 ms there (ADR-3064), and never refuses.
   Headless runs of the live loop (a profile, for one) now split their frames too. They did not: a profile at a large
   window size drew each frame as one buffer beside the user's window.
4. **After macOS stops a buffer**, the rule follows ADR-2701, where a process recovers only by being replaced:
   - only the window's frame was stopped: renders go on, with every limit halved for the rest of the process, logged,
     as long as a tiny stamped submission still runs;
   - a render's own piece was stopped, or that submission did not run: the render stops there, nothing more is submitted
     for it, and no other render starts in this process. The message says to save and restart. The window drops to its
     lighter ladder and keeps running so the project can be saved.
   The window's frames and the renders keep a ledger each (`gpu::WorkDomain`), so one never answers for the other. A
   supervised sequence render still resumes: its child exits with the GPU error code and a fresh process carries on.
5. **A render that cannot be cut is refused**, naming the asked size, the drawn size, the supersample and a size that
   should work: before anything is drawn when a target passes the device's texture limit or the frame's targets would
   take over two fifths of the machine's memory (128 bytes a drawn pixel), and during the frame when one 16-row band
   still takes over a second. That raises no GPU error and nothing restarts for it.
6. The job result and the render manifest carry `supersample` and `drawnSize`.
7. While a render inside the editor waits for its pieces, the window's events are pumped at most every 30 ms. The window
   is not redrawn between bands. At most one band of a render is queued ahead of a window frame.

`AVGEN_NO_SLICING=1` draws every pass whole and `AVGEN_SLICE_ROWS=n` cuts every pass into bands of n rows; the two are
the arms of the byte comparison.

## Left whole

- Compute passes (froxel fog, particles, simulation, culling, ecosystem emission): there is no scissor to cut them by,
  and their cost follows a grid or a count, not the picture.
- Passes of a fixed or small size: SDF shadow maps, the fog's sky map, the depth pyramid, the temporal slot copy.
- The distortion resolve (it sets its own scissor), debug lines, the overdraw and auxiliary debug views, the composition
  overlay, and the astral renderer, which submits for itself.

They still sit between the six fixed boundaries.

## Consequences

- A picture that rendered before is meant to be byte-identical: bands change neither the commands of a pass nor its
  pixel positions. The GPU tests compare bands with whole passes on a busy scene and on the example projects.
- A cold render pays about one wait per large pass on its first frame.
- A pass learned cheap whose cost then jumps many times over in a single frame is drawn whole that once.
- Vertex work is repeated in every band, so a pass that is mostly vertices gains less; the bands grow up to 100 ms there.
