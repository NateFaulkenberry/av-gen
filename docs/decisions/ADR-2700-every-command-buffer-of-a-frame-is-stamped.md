# ADR-2700: every command buffer of an offline frame carries a stamp, and the frame is written only if all of them landed

Status: accepted (2026-12-14), eng/115-raster-frames

Builds on ADR-2131 (the execution stamp), ADR-2445 (a frame is several command buffers).

## Context

The 2026-12-14 Neon Dreams raster film (1920x1080, 2106 frames) came out with five frames written with no error that were
far darker than their neighbours (frames 701, 736, 750, 1531, 1718; 736 entirely black), besides four render aborts (exit 5).
The overnight hybrid film had one abort and two such frames (175, 1542). `log show` for the raster run's window lists 11
`kIOGPUCommandBufferCallbackErrorHang` errors for the avgen process (with `GPURestart` events from the kernel's IOGPUScheduler
and, once, a `PageFault` on WindowServer's buffer): 4 coincide with the 4 aborts, to the second, and 7 do not abort anything.
The frame 736 black frame is the hang at 08:15:33.298; frame 701's is 08:15:13.352. So the message the renderer printed
("watchdog ... Timeout") was the wrong name: these are GPU hangs that macOS recovers with a GPU restart, and the process's
command buffers that were in flight at the restart are discarded (`...Hang` for the one that was running, `...InnocentVictim`
for those queued behind it).

Dawn reports none of it (no uncaptured error, no device loss, no failed `OnSubmittedWorkDone`). The ADR-2131 stamp is the
last command of the frame's LAST buffer only. A hang that discards a middle buffer of the frame (a cloud band, the scene
split, the volumetric pass) leaves the last buffer to run, stamp, and read back: a half-drawn frame, written as good.

## Decision

1. `gpu::Context::finishStamped(encoder, label)` replaces `encoder.Finish()` at every submission of the offline frame: the
   scene splits (ADR-2445), the cloud march bands, the environment seam, particles, the simulation, the frame tail, and the
   history frames. It ends the buffer with an execution stamp copied into a slot of a small ledger buffer and remembers the
   token and the label.
2. The readback ring's own buffer (the frame's last) copies the ledger slots recorded since the previous claim into its
   readback buffer after the pixels (`Context::claimLedger`, at most 256 slots). When the frame is mapped, `checkLedger`
   compares every token. A mismatch names the buffer(s) in the error (`readback ring, frame N, buffer(s) [clouds march band
   2/4]`), counts as a GPU error and fails the job. Because the claim takes everything since the last one, the stamps of
   discarded history and pre-roll frames are checked with the first frame after them: a hang there poisons the temporal
   history and is reported, not carried into the range.
3. The one-frame path (`SceneRenderer::renderSubmitted`) checks the ledger after its own stamp (`verifyLedgerNow`).
4. The error text no longer says "watchdog": it names a hang or a watchdog abort and both macOS error names.
5. `AVGEN_NO_LEDGER=1` returns to the plain `Finish()` (a measurement arm for "what the frames were before").

The pictures are unchanged; the stamp is an 8-byte copy per buffer (a dozen to twenty a frame).

## Consequences

A frame whose any submission did not run is never written. The render ends with exit code 5 and the frames before it on
disk (ADR-2701 goes on from there). Other `queue.Submit` sites (live preview, share outputs, readbacks) are not frames of an
offline render and are not stamped.
