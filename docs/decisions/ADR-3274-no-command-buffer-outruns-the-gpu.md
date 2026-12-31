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
   picture goes through `gpu::encodePass`. The cost of every pass is learned under its label and size. A pass predicted under
   150 ms is drawn as it always was, one pass in the frame's encoder: ordinary films are not cut. A pass predicted over
   150 ms is drawn in bands of rows under a scissor, 100 ms each, every band submitted, waited for and proved by a stamp.
   The first band keeps the pass's load operations and the others load what is there. A pass that was never measured, and
   is over 65,536 pixels, starts with a thin band whose time decides the rest, and no band of it takes more than a
   sixteenth of the picture. No pass reads its own target, so a band cannot see its neighbour. Cheap work gathered in one
   encoder is submitted, without a wait, when its predicted sum passes the limit.

   **A size answers for itself**, within a factor of two of the pixels. One label names every level of a glow, and until
   29 December 2026 one cost, scaled by the pixels, spoke for them all. The clock charges a pass with whatever overlapped it,
   so a level of a few pixels can read a tenth of a millisecond: scaled up to the first level, that is seconds. A size never drawn
   takes the dearer of what the nearest sizes on either side say, and that never makes it cheap: under the limit, a render
   still starts it with a thin band, until that size itself was measured. The live window, whose scale moves in mid-show,
   draws it whole only when a quarter of the limit would cover the expected cost. A stamp the driver did not write reads
   0 ms and is not a measurement.
   Measured without a window on Glowmere Valley 2 at 1280x720, High: with one cost for a label the motion blur's 2304-pixel tile
   pass, 1 ms, made its full pass look like 280 ms, and 246 of 247 frames were cut and waited for. With a cost for each size
   it was 1 of 250, the second frame.

   **Bands begin and end on multiples of 32 rows.** With band edges anywhere else, shaders that take a screen derivative
   (`fwidth`) drew a few pixels differently: the energy shield, the trail and the portal, out of the 49 effect kinds.
   Bands of 8, 16, 22 and 90 rows differed and bands of 32, 64, 96 and 128 were equal to the bit. That the GPU draws in 32-pixel
   tiles is the likely reason; it is an inference from those sizes, not something measured.
3. **The live window** uses 60 ms bands above 90 ms, since a wait costs about 11 ms there (ADR-3064), and never refuses.
   Headless runs of the live loop (a profile, for one) now split their frames too. They did not: a profile at a large
   window size drew each frame as one buffer beside the user's window. A render's own limits do not protect the window:
   before this decision up to three whole frames of a render were queued ahead of it.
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
   take over two fifths of the machine's memory (128 bytes a drawn pixel), and during the frame when a band of the
   smallest size (32 rows, under 64) still takes over a second. That raises no GPU error and nothing restarts for it.
   A band's time is the wall clock, so a stall that is not the pass's own counts too. The first such band of a pass of
   one label and size is therefore not believed, once in a render: the next band is 32 rows and waited for, the pass is
   not learnt from that walk, and the log names it. A second refuses the render.
6. The job result and the render manifest carry `supersample` and `drawnSize`.
7. While a render inside the editor waits for its pieces, the window's events are pumped at most every 30 ms. The window
   is not redrawn between bands. At most one band of a render is queued ahead of a window frame.

## What the limits rest on

| Number | Evidence |
|---|---|
| about 5 s | The limit on an unloaded Mac: frames of 4.8 s ran, frames of about 5.5 s were stopped (ADR-2131). |
| 400 to 540 ms | Whole Neon Dreams frames in one buffer, stopped in 4 of 12 runs while something else used the GPU (ADR-2445). The lowest time on record for a buffer that was not a cloud march. |
| 70 to 220 ms | Cloud march bands, stopped as a hang and not a timeout, measured from submit (ADR-2710). Seen only for the march, whose own 25 ms rule is unchanged. |
| 150 ms, the trigger | About 2.7 times under 400 ms. No failure on record sets it exactly; it is a margin. The two failures above give no pass time, as their stamps never came back. |
| 100 ms, the band | A prediction that is wrong by three still stays under 400 ms, and larger bands cost less (below). |

The first version cut passes over 40 ms into 25 ms bands, the cloud march's number. It made Liminal at 1080p about 20%
slower on a quiet Mac, for a risk nothing on record shows at that length.

`AVGEN_NO_SLICING=1` draws every pass whole and `AVGEN_SLICE_ROWS=n` cuts every pass into bands of n rows, rounded up to a
multiple of 32; the two are the arms of the byte comparison.

## Left whole

- Compute passes (froxel fog, particles, simulation, culling, ecosystem emission): there is no scissor to cut them by,
  and their cost follows a grid or a count, not the picture.
- Passes of a fixed or small size: SDF shadow maps, the fog's sky map, the depth pyramid, the temporal slot copy.
- The distortion resolve (it sets its own scissor), debug lines, the overdraw and auxiliary debug views, the composition
  overlay, and the astral renderer, which submits for itself.

They still sit between the six fixed boundaries.

## Cost

Measured on a quiet Mac, slicing on against `AVGEN_NO_SLICING=1`, seconds for 60 frames.

- Nothing cut: Liminal 1080p 6.5 against 6.4; Liminal 2880x1620 13.7 against 13.6; Neon Dreams 1080p 72.7 against 72.7.
- A frame that waits at all loses about 13 ms at Liminal 1080p, probably because the CPU no longer prepares the next frame
  while the GPU works. Each further band adds 2 to 3 ms of GPU time, waited for or not.
- Where a pass is cut (Liminal 3456x1944, one pass of 170 ms; two runs each, with other work on the CPU): 19.7 whole, 22.7
  in 60 ms bands, 22.9 in 100 ms, 22.0 in 150 ms, so 12 to 16% more. At 3840x2160, two passes cut, no whole run made: 29.9,
  28.4 and 28.8. Most of it is the waiting, so the band size matters little and 100 ms keeps the wider margin: the longest
  band at that setting was 149 ms.

## Consequences

- A picture that rendered before is meant to be byte-identical: bands change neither the commands of a pass nor its
  pixel positions. The GPU tests compare bands with whole passes on a busy scene, on the example projects and on the
  effects that draw their own geometry.
- A cold render pays about one wait per large pass on its first frame.
- **Known limit.** A pass learned cheap whose cost jumps in a single frame is drawn whole that once. From just under
  150 ms, three times the cost is about 450 ms, inside the range that has been stopped. ADR-3386 closes this after an edit,
  a scene swap and a camera cut for the volume and SDF marches and for passes above 40 ms. It stays for cheaper passes, for a
  jump that a route or a cue drives, and for camera cuts and scene swaps in a show.
- Vertex work is repeated in every band, so a pass that is mostly vertices gains less; the bands grow up to 150 ms there.

## Addendum: a lost piece ends the frame in every world, and between the passes

Two ways a frame went on submitting after a piece had not run, both closed:

- **A portal's other world** is drawn first, inside this world's frame. This world's slicer forgot failures when its own
  passes began, after that, so a piece lost behind the portal was forgotten and the whole frame followed it. The slicer now
  begins the frame before the portal's world is drawn, and a frame that lost a piece there draws nothing of its own. Once the
  camera had crossed, nothing cleared an earlier failure at all; now the next frame starts clean.
- **The fixed boundaries** between the frame's parts submitted what the encoder held whether or not a piece had been lost.
  They send nothing after a failure.
