# ADR-2982: The GPU-lock status says only what the person needs

Status: accepted

## Context

The status bar showed "GPU lock: waiting for gv3-test (pid 4121)" while another process held the GPU, and "GPU lock: held by this Studio" while this Studio did. An agent's name and a process id mean nothing to the person at the keyboard, and "held by this Studio" is the normal state of a show, not news.

## Decision

While this Studio waits for the GPU, the status item reads "Waiting for the GPU: another render is using it", whoever the holder is. While this Studio holds the lock it shows nothing. `gpuLockText` (ui/shell/status_logic.*) is the one place that decides; the status bar and the show chip's tooltip both read it, so both change together. The holder's name and pid stay in the engine's `session.info` for anyone who asks the engine.
