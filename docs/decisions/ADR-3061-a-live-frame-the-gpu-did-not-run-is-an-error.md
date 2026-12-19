# ADR-3061: a live frame the GPU did not run is a GPU error, and the editor says so

Status: accepted (2026-12-18), eng/project-loading

Builds on ADR-2131 (the execution stamp), ADR-2700 (the ledger: every buffer of a frame is stamped), ADR-2701 (after a
GPU failure nothing in-process brings drawing back), ADR-3060 (the live frame is split).

## Context

The offline paths prove every frame because they read it back. The live editor read nothing back: its frame went to the
swapchain. When macOS aborted one of its command buffers and then ignored the rest, the window froze half-drawn while the
run's exit line said "GPU errors: 0" and the exit code was 0. Splitting the frame (ADR-3060) also stamps every buffer into
the ledger, which nothing in the live loop claimed.

## Decision

1. `gpu::LiveFrameCheck`: a ring of four small mappable buffers. At the end of the frame's final encoder `arm` claims the
   ledger (every buffer stamped since the last claim) into a slot and stamps the final buffer itself after it; `submitted`
   starts the slot's map; `poll`, once a frame, never blocks and checks every slot that has landed. A mismatch is
   `Context::reportNotExecuted("live frame, buffer(s) [...]")`: it is counted in the run's GPU errors (exit 5) and names
   the buffers. With every slot in flight the frame goes unarmed and its buffers wait in the ledger for the next claim.
2. On a frame that did not run, the live ladder drops to its lowest level at once (unless the person pinned it).
3. After 30 frames in a row that did not run, macOS is ignoring the process. The log says so, and an interactive run shows
   a system alert (drawn by macOS, not by the stalled GPU queue): "Save and Quit" (when the project has a file and
   unsaved changes), "Quit" and "Keep Open". A scripted run (`--frames`, a UI script, `--capture-ui`) does not show it.

## Consequences

A hang in the editor is no longer silent: it is a GPU error in the count and the exit code, with the buffer named. The
check costs two small buffer copies and one map a frame. Recovery inside the process stays impossible (ADR-2701); what
changes is that the person is told and can save before restarting.
