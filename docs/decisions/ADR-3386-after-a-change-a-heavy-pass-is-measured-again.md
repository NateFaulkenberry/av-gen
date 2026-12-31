# ADR-3386: after a change a heavy pass is measured again, and the window works in smaller pieces beside a render

**Status:** Accepted. **Date:** 29 December 2026. Builds on ADR-3274 and ADR-3367.

## Context

The slicer cuts a pass by what it cost before. A pass that was cheap and turns heavy in one frame is drawn whole that once.
An edit can do that (more steps through a fog), and so can a camera cut or another scene. On 29 December macOS stopped one
command buffer of a Studio with "Impacting Interactivity" while a heavy enclosed scene was being edited. The system log does
not say which pass it was or how long it ran. **That such a jump, or a render beside the window, caused it is a reading of
the code, not something shown.** It was not reproduced, on purpose.

## Decision

1. **A change makes some costs doubtful.** After it, every march (the volume march and the SDF march, whatever they cost and
   however small they are) and every pass expected above 40 ms starts with a thin waited band again, until it is measured.
   The GPU's clock answers frames late, so an answer for a frame drawn before the change is not taken for one after it.
2. **What counts as a change** (`gpu::ChangeWatch`): the project's authored revision, another scene, a new
   `camera.cutSerial`. Routes, MIDI, cues and moving cameras change none of the first. A slider makes its edit when it is let
   go. A change that goes on in every frame counts at most twice a second, and once more when it ends. A render counts every
   change, since a wait costs it little.
3. **In a show only an edit counts.** Its cameras cut on the beat and its cues swap scenes, and each wait could drop a frame.
   A show nobody edits is drawn in the same pieces as before; a test holds the plan of two minutes of one.
4. **While a render of this Studio holds the GPU, the window's limits are halved**: bands of 30 ms above 45 ms. In a show
   renders pause, so nothing changes there. After macOS stopped a buffer the limits are halved already, and are not halved
   twice.
5. **Costs handed from one render to the next are doubted as after a change.** A rehearsal's takes share one book of costs
   (ADR-1805), and each take starts at its own moment, with a new renderer that has no earlier frame to see the cut
   against. So the job counts the change when it starts. Its warm-up and its own renderer draw the same moment, so between
   those two nothing is doubted.

## Cost

The live loop without a window, 1280x720, High, 300 frames, two runs of each. Other work was on the Mac, so only frames of
one run are compared.

- **A show with no edits:** Event Horizon and Glowmere Valley 2 are cut in the same frame, the first, with the same number of
  waits (92 and 117) as before this decision.
- **An edit every 30 frames:** in Glowmere Valley 2 the frame after an edit measures the volume march again with 3 waits, and
  took 8 and 18 ms longer than the other frames (medians of the two runs). Event Horizon has no march and no pass above
  40 ms, so nothing was measured again.

## Left open

- A pass under 40 ms that is not a march and jumps in one frame is still drawn whole that once.
- A jump that a route or a cue drives, a seek along the timeline, and in a show a cut or a scene swap.
- The scene pass holds the water and the models' own shaders. It takes part only above 40 ms.
- The cloud march keeps its own 25 ms rule. The low-resolution SDF shadow pass does not go through the slicer.
- Renders in other processes do not lower the window's limits.

## Compute passes, not cut and not counted

Particles, simulations, the light volumes, the cluster lists and the culling run as compute. What it would take:

- **To count them:** a label and a size for each dispatch (particles, cells, froxels), their timestamps handed to the slicer as
  for a render pass, and their predicted time added to what the open encoder holds, so that the encoder is submitted before it
  grows long. Nothing is waited for and no picture changes. This is the smaller step: one call for each of about 20 places.
- **To cut them:** a dispatch has no scissor. Each shader would take a first index and a count, or a slab of the volume, as an
  offset in its uniforms. That suits passes whose items are independent: one particle update, one slab of a light volume.
  A step that reads its neighbours cannot be split inside one pass over the grid unless it writes to another buffer than it
  reads, and a sort or a prefix sum can only be cut between its rounds. Every shader needs its own proof that the results
  are the same to the bit.
